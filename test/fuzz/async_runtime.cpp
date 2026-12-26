#include "Halide.h"

#ifndef WEAK
#define WEAK
#define HALIDE_FUZZ_DEFINED_WEAK 1
#endif
#ifndef ALWAYS_INLINE
#define ALWAYS_INLINE inline
#define HALIDE_FUZZ_DEFINED_ALWAYS_INLINE 1
#endif
#include "async_interface.h"
#ifdef HALIDE_FUZZ_DEFINED_WEAK
#undef WEAK
#undef HALIDE_FUZZ_DEFINED_WEAK
#endif
#ifdef HALIDE_FUZZ_DEFINED_ALWAYS_INLINE
#undef ALWAYS_INLINE
#undef HALIDE_FUZZ_DEFINED_ALWAYS_INLINE
#endif

#include "fuzz_helpers.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// Fuzz test for Halide's unified asynchronous runtime (`HalideRuntime.h`
// `_async` ABI, `async_timeline.h`, `async_runtime.cpp`, and non-blocking
// thread-pool execution in `thread_pool_common.h`).
//
// Each fuzz iteration generates 1..3 concurrent random DAGs mixing:
//   - Multi-lane CPU parallel & serial `run_async` tasks (both struct closures
//     and `arg_is_buffer` snapshot arguments),
//   - Injected per-tile runtime failures (`require` / extern error codes),
//   - `malloc_async` (including large parallel `zero_init`) + deferred `free_async`,
//   - `buffer_malloc_async`, `buffer_crop_async` (2D crops & 1D slices), and
//     `buffer_free_async` crop/allocation retirement,
//   - Heterogeneous `buffer_copy_async` across Host, a callback-driven mock GPU,
//     and a Vulkan-style poll/wait-only mock GPU (including 2-hop D1->Host->D2
//     bounces),
//   - Virtual joins, lane fences, manual `signal_async` gates signaled from
//     helper threads, and mid-flight `query_async` / timed `wait_async`
//     (`wait_all` and `wait_any`),
// while concurrently mutating `halide_set_num_threads` and
// `halide_thread_pool_keep_awake`. Results are checked against a deterministic
// reference oracle and a custom allocator leak/corruption detector, under a
// deadlock watchdog.

using namespace Halide;
using Halide::Internal::JITSharedRuntime;

namespace {

// ============================================================================
// Watchdog & Diagnostics
// ============================================================================

std::mutex g_diag_mutex;
std::string g_current_dag_desc;
std::atomic<int64_t> g_last_progress_ms{0};

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void mark_progress() {
    g_last_progress_ms.store(now_ms(), std::memory_order_relaxed);
}

[[noreturn]] void fail_fuzz(const char *file, int line, const char *msg) {
    std::scoped_lock lock(g_diag_mutex);
    fprintf(stderr, "%s:%d: Async runtime fuzz failure: %s\nDAG:\n%s\n",
            file, line, msg, g_current_dag_desc.c_str());
    fflush(stderr);
    abort();
}

#define FUZZ_CHECK(cond)                          \
    do {                                          \
        if (!(cond)) {                            \
            fail_fuzz(__FILE__, __LINE__, #cond); \
        }                                         \
    } while (0)

void ensure_watchdog_started() {
    static std::once_flag once;
    std::call_once(once, [] {
        mark_progress();
        std::thread([] {
            const std::string env = Internal::get_env_variable("HL_ASYNC_RUNTIME_FUZZ_TIMEOUT");
            const int64_t timeout_ms = (env.empty() ? 60 : atoi(env.c_str())) * 1000;
            while (true) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (now_ms() - g_last_progress_ms.load(std::memory_order_relaxed) > timeout_ms) {
                    std::scoped_lock lock(g_diag_mutex);
                    fprintf(stderr, "No progress for %d s in async_runtime fuzz test. Deadlock?\nDAG:\n%s\n",
                            (int)(timeout_ms / 1000), g_current_dag_desc.c_str());
                    fflush(stderr);
                    abort();
                }
            }
        }).detach();
    });
}

constexpr uint64_t alloc_live_magic = 0x484C4153594E4331ULL;
constexpr uint64_t alloc_freed_magic = 0xDEAD4153594E4330ULL;

struct alignas(64) TrackedAllocHeader {
    uint64_t magic;
    size_t requested_size;
    void *raw_base;
};

std::atomic<int64_t> g_live_host_allocs{0};
std::atomic<int64_t> g_live_gpu_allocs{0};

extern "C" void *tracked_halide_malloc(void * /*user_context*/, size_t x) {
    size_t total = sizeof(TrackedAllocHeader) + 64 + ((x + 63) & ~size_t(63)) + 64;
    uint8_t *raw = static_cast<uint8_t *>(std::malloc(total));
    if (!raw) {
        return nullptr;
    }
    uintptr_t user_addr = (reinterpret_cast<uintptr_t>(raw) + sizeof(TrackedAllocHeader) + 63) & ~uintptr_t(63);
    auto *hdr = reinterpret_cast<TrackedAllocHeader *>(user_addr) - 1;
    hdr->magic = alloc_live_magic;
    hdr->requested_size = x;
    hdr->raw_base = raw;
    g_live_host_allocs.fetch_add(1, std::memory_order_relaxed);
    return reinterpret_cast<void *>(user_addr);
}

extern "C" void tracked_halide_free(void * /*user_context*/, void *ptr) {
    if (!ptr) {
        return;
    }
    auto *hdr = static_cast<TrackedAllocHeader *>(ptr) - 1;
    FUZZ_CHECK(hdr->magic == alloc_live_magic);
    hdr->magic = alloc_freed_magic;
    void *raw = hdr->raw_base;
    std::free(raw);
    int64_t rem = g_live_host_allocs.fetch_sub(1, std::memory_order_relaxed) - 1;
    FUZZ_CHECK(rem >= 0);
}

extern "C" void silent_halide_error(void * /*user_context*/, const char * /*msg*/) {
}

// ============================================================================
// Runtime Symbol Table & Mock GPU Backends
// ============================================================================

struct RuntimeSyms {
    const halide_async_interface_t *(*host_interface_async)();
    int (*malloc_async)(void *, size_t, void **, const halide_async_interface_t *, uint32_t, int, halide_async_id_t *);
    int (*free_async)(void *, void *, const halide_async_interface_t *, uint32_t, int, halide_async_id_t *);
    int (*buffer_malloc_async)(void *, halide_buffer_t *, const halide_async_interface_t *, uint32_t, int, halide_async_id_t *);
    int (*buffer_free_async)(void *, halide_buffer_t *, uint32_t, int, halide_async_id_t *);
    int (*buffer_copy_async)(void *, halide_buffer_t *, const halide_async_interface_t *, halide_buffer_t *, uint32_t, int, halide_async_id_t *);
    int (*buffer_crop_async)(void *, const halide_buffer_t *, int, int, halide_buffer_t *, int, halide_async_id_t *);
    int (*run_async)(void *, void *, const char *,
                     int, int, int, int, int, int, int,
                     const halide_type_t[], void *[], const int8_t[],
                     const halide_async_interface_t *, uint32_t, int, halide_async_id_t *);
    int (*fence_async)(void *, const halide_async_interface_t *, uint32_t, int, halide_async_id_t *);
    int (*signal_async)(void *, int, halide_async_id_t *);
    int (*query_async)(void *, halide_async_id_t, bool *);
    int (*wait_async)(void *, int, halide_async_id_t *, uint32_t, uint64_t);
    int (*defer_cleanup_async)(void *, int, halide_async_id_t *, void (*)(void *, void *), void *);
    int (*set_num_threads)(int);
    int (*thread_pool_keep_awake)(bool);
    void (*shutdown_thread_pool)();
    halide_malloc_t (*set_custom_malloc)(halide_malloc_t);
    halide_free_t (*set_custom_free)(halide_free_t);
    halide_error_handler_t (*set_error_handler)(halide_error_handler_t);
};

template<typename Fn>
Fn find_rt_sym(const Target &t, const char *name) {
    void *p = JITSharedRuntime::find_symbol(t, name);
    FUZZ_CHECK(p != nullptr);
    return reinterpret_cast<Fn>(p);
}

void noop_mod_ref() {
}

struct FuzzMockGpu {
    halide_device_interface_impl_t sync_impl{};
    halide_device_interface_t sync_iface{};
    halide_async_interface_impl_t async_impl{};
    halide_async_interface_t async_iface{};
    const RuntimeSyms *syms = nullptr;
    uint32_t transfer_lane = 0;
};

FuzzMockGpu g_mock_gpu_a;
FuzzMockGpu g_mock_gpu_b;

void free_mock_gpu_mem_cleanup(void * /*ctx*/, void *ptr) {
    std::free(ptr);
    int64_t rem = g_live_gpu_allocs.fetch_sub(1, std::memory_order_relaxed) - 1;
    FUZZ_CHECK(rem >= 0);
}

template<FuzzMockGpu *G>
struct FuzzMockGpuOps {
    static int buffer_malloc_async(void *ctx, halide_buffer_t *buf, uint32_t /*flags*/,
                                   int count, halide_async_id_t *async_ids) {
        size_t bytes = buf->size_in_bytes();
        void *mem = std::malloc(bytes > 0 ? bytes : 1);
        FUZZ_CHECK(mem != nullptr);
        std::memset(mem, 0, bytes > 0 ? bytes : 1);
        g_live_gpu_allocs.fetch_add(1, std::memory_order_relaxed);
        buf->device = reinterpret_cast<uint64_t>(mem);
        buf->device_interface = &G->sync_iface;
        return G->syms->fence_async(ctx, nullptr, 0, count, async_ids);
    }

    static int buffer_free_async(void *ctx, halide_buffer_t *buf, uint32_t /*flags*/,
                                 int count, halide_async_id_t *async_ids) {
        void *dev_mem = reinterpret_cast<void *>(buf->device);
        buf->device = 0;
        buf->device_interface = nullptr;
        buf->set_device_dirty(false);
        return G->syms->defer_cleanup_async(ctx, count, async_ids,
                                            dev_mem != nullptr ? free_mock_gpu_mem_cleanup : nullptr,
                                            dev_mem);
    }

    static int buffer_copy_async(void *ctx, halide_buffer_t *src,
                                 const halide_async_interface_t *dst_async_interface,
                                 halide_buffer_t *dst, uint32_t /*flags*/,
                                 int count, halide_async_id_t *async_ids) {
        const halide_async_interface_t *host = G->syms->host_interface_async();
        uint32_t lane_flags = halide_async_queue_transfer | HALIDE_ASYNC_QUEUE_LANE(G->transfer_lane);
        if (dst_async_interface == &G->async_iface) {
            if (src->device_interface != nullptr && src->device_interface != &G->sync_iface && src->device_dirty()) {
                return halide_error_code_incompatible_device_interface;
            }
            halide_buffer_t src_view = *src;
            if (src->device_interface == &G->sync_iface && src->device_dirty()) {
                src_view.host = reinterpret_cast<uint8_t *>(src->device);
            }
            src_view.device = 0;
            src_view.device_interface = nullptr;
            src_view.set_device_dirty(false);

            halide_buffer_t dst_view = *dst;
            dst_view.host = reinterpret_cast<uint8_t *>(dst->device);
            dst_view.device = 0;
            dst_view.device_interface = nullptr;
            dst_view.set_device_dirty(false);
            return G->syms->buffer_copy_async(ctx, &src_view, host, &dst_view, lane_flags, count, async_ids);
        }
        if (dst_async_interface == host && src->device_interface == &G->sync_iface) {
            halide_buffer_t src_view = *src;
            src_view.host = reinterpret_cast<uint8_t *>(src->device);
            src_view.device = 0;
            src_view.device_interface = nullptr;
            src_view.set_device_dirty(false);
            return G->syms->buffer_copy_async(ctx, &src_view, host, dst, lane_flags, count, async_ids);
        }
        return halide_error_code_incompatible_device_interface;
    }
};

template<FuzzMockGpu *G>
void setup_mock_gpu(const RuntimeSyms &s, uint32_t lane) {
    *G = FuzzMockGpu{};
    G->syms = &s;
    G->transfer_lane = lane;
    G->sync_impl.use_module = noop_mod_ref;
    G->sync_impl.release_module = noop_mod_ref;
    G->sync_impl.async_interface = &G->async_iface;
    G->sync_iface.impl = &G->sync_impl;

    G->async_impl.use_module = noop_mod_ref;
    G->async_impl.release_module = noop_mod_ref;
    G->async_impl.device_interface = &G->sync_iface;
    G->async_impl.buffer_malloc_async = &FuzzMockGpuOps<G>::buffer_malloc_async;
    G->async_impl.buffer_free_async = &FuzzMockGpuOps<G>::buffer_free_async;
    G->async_impl.buffer_copy_async = &FuzzMockGpuOps<G>::buffer_copy_async;

    G->async_iface = *s.host_interface_async();
    G->async_iface.impl = &G->async_impl;
}

const RuntimeSyms &get_runtime_syms(const Target &t) {
    static RuntimeSyms syms{};
    static std::once_flag init_once;
    std::call_once(init_once, [&] {
        Var x;
        Func warmup;
        warmup(x) = x;
        warmup.compile_jit(t);

        syms.host_interface_async = find_rt_sym<decltype(syms.host_interface_async)>(t, "halide_host_interface_async");
        syms.malloc_async = find_rt_sym<decltype(syms.malloc_async)>(t, "halide_malloc_async");
        syms.free_async = find_rt_sym<decltype(syms.free_async)>(t, "halide_free_async");
        syms.buffer_malloc_async = find_rt_sym<decltype(syms.buffer_malloc_async)>(t, "halide_buffer_malloc_async");
        syms.buffer_free_async = find_rt_sym<decltype(syms.buffer_free_async)>(t, "halide_buffer_free_async");
        syms.buffer_copy_async = find_rt_sym<decltype(syms.buffer_copy_async)>(t, "halide_buffer_copy_async");
        syms.buffer_crop_async = find_rt_sym<decltype(syms.buffer_crop_async)>(t, "halide_buffer_crop_async");
        syms.run_async = find_rt_sym<decltype(syms.run_async)>(t, "halide_run_async");
        syms.fence_async = find_rt_sym<decltype(syms.fence_async)>(t, "halide_fence_async");
        syms.signal_async = find_rt_sym<decltype(syms.signal_async)>(t, "halide_signal_async");
        syms.query_async = find_rt_sym<decltype(syms.query_async)>(t, "halide_query_async");
        syms.wait_async = find_rt_sym<decltype(syms.wait_async)>(t, "halide_wait_async");
        syms.defer_cleanup_async = find_rt_sym<decltype(syms.defer_cleanup_async)>(t, "halide_defer_cleanup_async");
        syms.set_num_threads = find_rt_sym<decltype(syms.set_num_threads)>(t, "halide_set_num_threads");
        syms.thread_pool_keep_awake = find_rt_sym<decltype(syms.thread_pool_keep_awake)>(t, "halide_thread_pool_keep_awake");
        syms.shutdown_thread_pool = find_rt_sym<decltype(syms.shutdown_thread_pool)>(t, "halide_shutdown_thread_pool");
        syms.set_custom_malloc = find_rt_sym<decltype(syms.set_custom_malloc)>(t, "halide_set_custom_malloc");
        syms.set_custom_free = find_rt_sym<decltype(syms.set_custom_free)>(t, "halide_set_custom_free");
        syms.set_error_handler = find_rt_sym<decltype(syms.set_error_handler)>(t, "halide_set_error_handler");

        syms.set_custom_malloc(tracked_halide_malloc);
        syms.set_custom_free(tracked_halide_free);
        syms.set_error_handler(silent_halide_error);

        setup_mock_gpu<&g_mock_gpu_a>(syms, 6);
        setup_mock_gpu<&g_mock_gpu_b>(syms, 7);
    });
    return syms;
}

// ============================================================================
// Worker Task Kernels for Fuzz DAGs
// ============================================================================

inline uint32_t mix_vals(uint32_t a, uint32_t b, uint32_t c, int x, int y) {
    uint32_t h = a * 2654435761u ^ (b * 2246822519u + c);
    h ^= uint32_t(x * 73856093 ^ y * 19349663);
    return (h << 13) | (h >> 19);
}

struct ComputeStructClosure {
    const uint32_t *in0;
    const uint32_t *in1;
    uint32_t *out;
    int width;
    int height;
    int rows_per_tile;
    uint32_t op_const;
    int fail_tile;
    int fail_code;
    std::atomic<int> *exec_counter;
};

extern "C" int fuzz_compute_struct_task(void * /*ctx*/, int idx, uint8_t *closure_bytes) {
    const auto *c = reinterpret_cast<const ComputeStructClosure *>(closure_bytes);
    c->exec_counter->fetch_add(1, std::memory_order_relaxed);
    if (idx == c->fail_tile) {
        return c->fail_code;
    }
    int y0 = idx * c->rows_per_tile;
    int y1 = std::min(y0 + c->rows_per_tile, c->height);
    for (int y = y0; y < y1; y++) {
        for (int x = 0; x < c->width; x++) {
            int off = y * c->width + x;
            c->out[off] = mix_vals(c->in0[off], c->in1[off], c->op_const, x, y);
        }
    }
    return halide_error_code_success;
}

struct ComputeBufSnapArgs {
    halide_buffer_t *in0;
    halide_buffer_t *in1;
    halide_buffer_t *out;
    uint32_t op_const;
    int32_t fail_tile;
    int32_t fail_code;
    std::atomic<int> *exec_counter;
};

extern "C" int fuzz_compute_bufsnap_task(void * /*ctx*/, int idx, uint8_t *closure_bytes) {
    const auto *a = reinterpret_cast<const ComputeBufSnapArgs *>(closure_bytes);
    a->exec_counter->fetch_add(1, std::memory_order_relaxed);
    if (idx == a->fail_tile) {
        return a->fail_code;
    }
    int w = a->out->dim[0].extent;
    int y = a->out->dim[1].min + idx;
    const uint32_t *p0 = reinterpret_cast<const uint32_t *>(a->in0->host);
    const uint32_t *p1 = reinterpret_cast<const uint32_t *>(a->in1->host);
    uint32_t *po = reinterpret_cast<uint32_t *>(a->out->host);
    int s0_y = a->in0->dim[1].stride;
    int s1_y = a->in1->dim[1].stride;
    int so_y = a->out->dim[1].stride;
    for (int i = 0; i < w; i++) {
        int x = a->out->dim[0].min + i;
        uint32_t v0 = p0[(y - a->in0->dim[1].min) * s0_y + (x - a->in0->dim[0].min)];
        uint32_t v1 = p1[(y - a->in1->dim[1].min) * s1_y + (x - a->in1->dim[0].min)];
        po[idx * so_y + i] = mix_vals(v0, v1, a->op_const, x, y);
    }
    return halide_error_code_success;
}

struct ScratchVerifyClosure {
    uint32_t *ptr;
    size_t count;
    bool expect_zero;
    std::atomic<int> *exec_counter;
};

extern "C" int fuzz_scratch_verify_task(void * /*ctx*/, int idx, uint8_t *closure_bytes) {
    const auto *c = reinterpret_cast<const ScratchVerifyClosure *>(closure_bytes);
    c->exec_counter->fetch_add(1, std::memory_order_relaxed);
    size_t chunk = 1024;
    size_t start = size_t(idx) * chunk;
    size_t end = std::min(start + chunk, c->count);
    for (size_t i = start; i < end; i++) {
        if (c->expect_zero) {
            FUZZ_CHECK(c->ptr[i] == 0);
        }
        c->ptr[i] = uint32_t(i ^ 0xA5A5A5A5u);
    }
    return halide_error_code_success;
}

// ============================================================================
// Random DAG Model & Generator
// ============================================================================

enum class DagOpKind : uint8_t {
    Compute = 0,
    Copy = 1,
    CropCompute = 2,
    FenceOrGate = 3,
    ScratchAllocFree = 4,
    MidFlightProbe = 5,
};

enum class MemSpace : uint8_t {
    Host = 0,
    GpuA = 1,
    GpuB = 2,
};

struct DagOp {
    DagOpKind kind = DagOpKind::Compute;
    int src0 = 0;
    int src1 = 0;
    int dst = 0;
    uint8_t lane = 0;
    bool serial = false;
    bool use_buf_snap_args = false;
    bool zero_init = false;
    bool manual_gate = false;
    bool wait_any = false;
    bool duplicate_deps = false;
    MemSpace target_space = MemSpace::Host;
    uint32_t op_const = 1;
    uint32_t gate_delay_us = 0;
    uint32_t timeout_ns = 0;
    size_t scratch_elems = 64;
    int rows_per_tile = 1;
    int fail_tile = -1;
    int fail_code = halide_error_code_requirement_failed;
    int crop_x0 = 0, crop_w = 1, crop_y0 = 0, crop_h = 1;
};

struct FuzzDag {
    int num_buffers = 3;
    int width = 16;
    int height = 8;
    uint32_t init_seed = 1;
    std::vector<DagOp> ops;
};

FuzzDag generate_dag(FuzzingContext &fuzz) {
    FuzzDag d;
    d.num_buffers = fuzz.ConsumeIntegralInRange<int>(2, 6);
    d.width = fuzz.ConsumeIntegralInRange<int>(4, 32);
    d.height = fuzz.ConsumeIntegralInRange<int>(4, 24);
    d.init_seed = fuzz.ConsumeIntegralInRange<uint32_t>(1, 1000000);

    int num_ops = fuzz.ConsumeIntegralInRange<int>(5, 20);
    d.ops.reserve(num_ops);

    static const int error_codes[] = {
        halide_error_code_generic_error,
        halide_error_code_requirement_failed,
        halide_error_code_out_of_memory,
        halide_error_code_device_run_failed,
    };

    for (int i = 0; i < num_ops; i++) {
        DagOp op;
        int k = fuzz.ConsumeIntegralInRange<int>(0, 11);
        if (k <= 4) {
            op.kind = DagOpKind::Compute;
        } else if (k <= 6) {
            op.kind = DagOpKind::Copy;
        } else if (k == 7) {
            op.kind = DagOpKind::CropCompute;
        } else if (k == 8) {
            op.kind = DagOpKind::FenceOrGate;
        } else if (k == 9) {
            op.kind = DagOpKind::ScratchAllocFree;
        } else {
            op.kind = DagOpKind::MidFlightProbe;
        }

        op.src0 = fuzz.ConsumeIntegralInRange<int>(0, d.num_buffers - 1);
        op.src1 = fuzz.ConsumeIntegralInRange<int>(0, d.num_buffers - 1);
        op.dst = fuzz.ConsumeIntegralInRange<int>(0, d.num_buffers - 1);
        // Keep dst distinct from src0/src1 on Compute/CropCompute so parallel tiles
        // never race reading and writing the same buffer in-place across overlapping coords!
        if ((op.kind == DagOpKind::Compute || op.kind == DagOpKind::CropCompute) && d.num_buffers >= 2) {
            while (op.dst == op.src0 || (d.num_buffers >= 3 && op.dst == op.src1)) {
                op.dst = (op.dst + 1) % d.num_buffers;
            }
            if (op.dst == op.src1) {
                op.src1 = op.src0;
            }
        }

        op.lane = fuzz.ConsumeIntegralInRange<uint8_t>(0, 4);
        op.serial = fuzz.ConsumeBool();
        op.use_buf_snap_args = fuzz.ConsumeBool();
        op.zero_init = fuzz.ConsumeBool();
        op.manual_gate = fuzz.ConsumeBool();
        op.wait_any = fuzz.ConsumeBool();
        op.duplicate_deps = fuzz.ConsumeBool();
        op.target_space = static_cast<MemSpace>(fuzz.ConsumeIntegralInRange<int>(0, 2));
        op.op_const = fuzz.ConsumeIntegralInRange<uint32_t>(1, 0x7FFFFFFFu);
        op.gate_delay_us = fuzz.ConsumeIntegralInRange<uint32_t>(0, 250);
        op.timeout_ns = fuzz.ConsumeBool() ? 0 : fuzz.ConsumeIntegralInRange<uint32_t>(1000, 50000);
        op.scratch_elems = fuzz.ConsumeBool() ?
                               fuzz.ConsumeIntegralInRange<size_t>(16, 512) :
                               fuzz.ConsumeIntegralInRange<size_t>(16384, 24576);  // >64 KB parallel memset
        op.rows_per_tile = fuzz.ConsumeIntegralInRange<int>(1, std::max(1, d.height / 2));

        int num_tiles = op.use_buf_snap_args ? d.height : ((d.height + op.rows_per_tile - 1) / op.rows_per_tile);
        if (op.kind == DagOpKind::Compute && fuzz.ConsumeIntegralInRange<int>(0, 6) == 0) {
            op.fail_tile = fuzz.ConsumeIntegralInRange<int>(0, std::max(0, num_tiles - 1));
            op.fail_code = fuzz.PickValueInArray(error_codes);
        }

        op.crop_w = fuzz.ConsumeIntegralInRange<int>(1, d.width);
        op.crop_h = fuzz.ConsumeIntegralInRange<int>(1, d.height);
        op.crop_x0 = fuzz.ConsumeIntegralInRange<int>(0, d.width - op.crop_w);
        op.crop_y0 = fuzz.ConsumeIntegralInRange<int>(0, d.height - op.crop_h);

        d.ops.push_back(op);
    }
    return d;
}

std::string describe_dag(const FuzzDag &d) {
    std::ostringstream oss;
    oss << "buffers=" << d.num_buffers << " shape=" << d.width << "x" << d.height
        << " seed=" << d.init_seed << " ops=" << d.ops.size() << "\n";
    for (size_t i = 0; i < d.ops.size(); i++) {
        const auto &op = d.ops[i];
        oss << "  [" << i << "] kind=" << int(op.kind)
            << " src=(" << op.src0 << "," << op.src1 << ") dst=" << op.dst
            << " lane=" << int(op.lane) << " space=" << int(op.target_space)
            << " serial=" << op.serial << " fail_tile=" << op.fail_tile << "\n";
    }
    return oss.str();
}

const halide_async_interface_t *iface_for_space(const RuntimeSyms &s, MemSpace space) {
    switch (space) {
    case MemSpace::Host:
        return s.host_interface_async();
    case MemSpace::GpuA:
        return &g_mock_gpu_a.async_iface;
    case MemSpace::GpuB:
        return &g_mock_gpu_b.async_iface;
    }
    return s.host_interface_async();
}

void run_single_dag(const RuntimeSyms &s, const FuzzDag &d) {
    const halide_async_interface_t *host = s.host_interface_async();
    const int num_elems = d.width * d.height;

    // Reference oracle state per buffer:
    std::vector<std::vector<uint32_t>> ref_data(d.num_buffers, std::vector<uint32_t>(num_elems));
    std::vector<bool> ref_poisoned(d.num_buffers, false);

    // Live async runtime state per buffer:
    struct LiveBuf {
        halide_dimension_t dims[2];
        halide_buffer_t buf{};
        halide_async_id_t last_id = halide_async_id_ready;
        MemSpace current_space = MemSpace::Host;
    };
    std::vector<LiveBuf> live(d.num_buffers);

    for (int b = 0; b < d.num_buffers; b++) {
        auto &lb = live[b];
        lb.dims[0] = {0, d.width, 1, 0};
        lb.dims[1] = {0, d.height, d.width, 0};
        lb.buf.type = halide_type_of<uint32_t>();
        lb.buf.dimensions = 2;
        lb.buf.dim = lb.dims;

        FUZZ_CHECK(s.buffer_malloc_async(nullptr, &lb.buf, host,
                                         halide_async_malloc_zero_init | halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(b % 4),
                                         1, &lb.last_id) == 0);
        // Wait for initial allocation zero-fill, then seed initial values.
        FUZZ_CHECK(s.wait_async(nullptr, 1, &lb.last_id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);
        FUZZ_CHECK(lb.last_id == halide_async_id_ready);

        uint32_t *ptr = reinterpret_cast<uint32_t *>(lb.buf.host);
        for (int i = 0; i < num_elems; i++) {
            FUZZ_CHECK(ptr[i] == 0);
            uint32_t val = mix_vals(d.init_seed, uint32_t(b), uint32_t(i), i % d.width, i / d.width);
            ptr[i] = val;
            ref_data[b][i] = val;
        }
        lb.buf.set_host_dirty(true);
    }

    // Keep closure backing storage alive in case an unpoisoned task is still in-flight
    // (closures are copied inline by run_async, so putting them on the loop iteration's
    // local stack frame ALSO continually fuzzes stack-closure lifetime safety!).
    std::atomic<int> healthy_exec_counter{0};
    std::atomic<int> poisoned_exec_counter{0};
    std::vector<std::thread> gate_threads;

    auto ensure_on_host = [&](int b) {
        auto &lb = live[b];
        if (lb.buf.device != 0) {
            if (lb.buf.device_dirty()) {
                FUZZ_CHECK(s.buffer_copy_async(nullptr, &lb.buf, host, &lb.buf,
                                               halide_async_queue_transfer | HALIDE_ASYNC_QUEUE_LANE(b % 3),
                                               1, &lb.last_id) == 0);
            }
            FUZZ_CHECK(s.buffer_free_async(nullptr, &lb.buf, 0, 1, &lb.last_id) == 0);
            lb.current_space = MemSpace::Host;
        }
    };

    for (const DagOp &op : d.ops) {
        switch (op.kind) {
        case DagOpKind::Compute: {
            ensure_on_host(op.src0);
            if (op.src1 != op.src0) {
                ensure_on_host(op.src1);
            }
            ensure_on_host(op.dst);

            bool input_poisoned = ref_poisoned[op.src0] || ref_poisoned[op.src1] || ref_poisoned[op.dst];

            halide_async_id_t deps[5];
            int dep_count = 0;
            deps[dep_count++] = live[op.src0].last_id;
            deps[dep_count++] = live[op.src1].last_id;
            deps[dep_count++] = live[op.dst].last_id;
            if (op.duplicate_deps) {
                deps[dep_count++] = live[op.src0].last_id;
                deps[dep_count++] = halide_async_id_ready;
            }

            uint32_t flags = halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(op.lane);
            if (op.serial) {
                flags |= halide_async_cpu_serial;
            }

            std::atomic<int> *counter_ptr = input_poisoned ? &poisoned_exec_counter : &healthy_exec_counter;

            if (op.use_buf_snap_args) {
                uint32_t c_val = op.op_const;
                int32_t f_tile = op.fail_tile;
                int32_t f_code = op.fail_code;
                halide_type_t types[7] = {
                    halide_type_of<void *>(),
                    halide_type_of<void *>(),
                    halide_type_of<void *>(),
                    halide_type_of<uint32_t>(),
                    halide_type_of<int32_t>(),
                    halide_type_of<int32_t>(),
                    halide_type_of<std::atomic<int> *>(),
                };
                void *args[8] = {&live[op.src0].buf, &live[op.src1].buf, &live[op.dst].buf,
                                 &c_val, &f_tile, &f_code, &counter_ptr, nullptr};
                int8_t is_buf[7] = {1, 1, 1, 0, 0, 0, 0};

                FUZZ_CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&fuzz_compute_bufsnap_task),
                                       "fuzz_bufsnap", d.height, 1, 1, 1, 1, 1, 0,
                                       types, args, is_buf, host, flags, dep_count, deps) == 0);
            } else {
                int num_tiles = (d.height + op.rows_per_tile - 1) / op.rows_per_tile;
                ComputeStructClosure sc{
                    reinterpret_cast<const uint32_t *>(live[op.src0].buf.host),
                    reinterpret_cast<const uint32_t *>(live[op.src1].buf.host),
                    reinterpret_cast<uint32_t *>(live[op.dst].buf.host),
                    d.width, d.height, op.rows_per_tile, op.op_const,
                    op.fail_tile, op.fail_code, counter_ptr};
                halide_type_t st_type(halide_type_struct, 0);
                st_type.info = sizeof(ComputeStructClosure);
                void *args[2] = {&sc, nullptr};

                FUZZ_CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&fuzz_compute_struct_task),
                                       "fuzz_struct", num_tiles, 1, 1, 1, 1, 1, 0,
                                       &st_type, args, nullptr, host, flags, dep_count, deps) == 0);
            }

            // Verify clobber-all invariant!
            for (int j = 1; j < dep_count; j++) {
                FUZZ_CHECK(deps[j] == deps[0]);
            }
            live[op.src0].last_id = deps[0];
            live[op.src1].last_id = deps[0];
            live[op.dst].last_id = deps[0];
            live[op.dst].buf.set_host_dirty(true);

            bool out_poisoned = input_poisoned || (op.fail_tile >= 0);
            ref_poisoned[op.src0] = out_poisoned;
            ref_poisoned[op.src1] = out_poisoned;
            ref_poisoned[op.dst] = out_poisoned;

            if (!out_poisoned) {
                std::vector<uint32_t> next_dst(num_elems);
                for (int y = 0; y < d.height; y++) {
                    for (int x = 0; x < d.width; x++) {
                        int off = y * d.width + x;
                        next_dst[off] = mix_vals(ref_data[op.src0][off], ref_data[op.src1][off], op.op_const, x, y);
                    }
                }
                ref_data[op.dst] = std::move(next_dst);
            }
            break;
        }

        case DagOpKind::Copy: {
            if (ref_poisoned[op.src0] || ref_poisoned[op.dst]) {
                break;
            }
            const halide_async_interface_t *dst_iface = iface_for_space(s, op.target_space);
            // If dst already holds a device allocation on a different GPU backend,
            // retire that old device allocation on host first (matching Halide's
            // no-interface-switching invariant).
            if (op.target_space != MemSpace::Host &&
                live[op.dst].buf.device != 0 &&
                live[op.dst].buf.device_interface != dst_iface->impl->device_interface) {
                ensure_on_host(op.dst);
            }

            halide_async_id_t deps[2] = {live[op.src0].last_id, live[op.dst].last_id};
            uint32_t flags = halide_async_queue_transfer | HALIDE_ASYNC_QUEUE_LANE(op.lane);

            FUZZ_CHECK(s.buffer_copy_async(nullptr, &live[op.src0].buf, dst_iface, &live[op.dst].buf,
                                           flags, 2, deps) == 0);
            FUZZ_CHECK(deps[0] == deps[1]);
            live[op.src0].last_id = deps[0];
            live[op.dst].last_id = deps[0];
            live[op.dst].current_space = op.target_space;

            if (op.src0 != op.dst) {
                ref_data[op.dst] = ref_data[op.src0];
            }
            break;
        }

        case DagOpKind::CropCompute: {
            ensure_on_host(op.src0);
            ensure_on_host(op.dst);

            bool input_poisoned = ref_poisoned[op.src0] || ref_poisoned[op.dst];
            halide_dimension_t src_crop_dims[2] = {
                {op.crop_x0, op.crop_w, live[op.src0].dims[0].stride, 0},
                {op.crop_y0, op.crop_h, live[op.src0].dims[1].stride, 0},
            };
            halide_dimension_t dst_crop_dims[2] = {
                {op.crop_x0, op.crop_w, live[op.dst].dims[0].stride, 0},
                {op.crop_y0, op.crop_h, live[op.dst].dims[1].stride, 0},
            };
            halide_buffer_t src_crop{};
            src_crop.type = halide_type_of<uint32_t>();
            src_crop.dimensions = 2;
            src_crop.dim = src_crop_dims;

            halide_buffer_t dst_crop{};
            dst_crop.type = halide_type_of<uint32_t>();
            dst_crop.dimensions = 2;
            dst_crop.dim = dst_crop_dims;

            halide_async_id_t deps[2] = {live[op.src0].last_id, live[op.dst].last_id};
            FUZZ_CHECK(s.buffer_crop_async(nullptr, &live[op.src0].buf, -1, 0, &src_crop, 2, deps) == 0);
            FUZZ_CHECK(s.buffer_crop_async(nullptr, &live[op.dst].buf, -1, 0, &dst_crop, 2, deps) == 0);

            std::atomic<int> *counter_ptr = input_poisoned ? &poisoned_exec_counter : &healthy_exec_counter;
            uint32_t c_val = op.op_const;
            int32_t f_tile = -1;
            int32_t f_code = 0;
            halide_type_t types[7] = {
                halide_type_of<void *>(),
                halide_type_of<void *>(),
                halide_type_of<void *>(),
                halide_type_of<uint32_t>(),
                halide_type_of<int32_t>(),
                halide_type_of<int32_t>(),
                halide_type_of<std::atomic<int> *>(),
            };
            void *args[8] = {&src_crop, &src_crop, &dst_crop, &c_val, &f_tile, &f_code, &counter_ptr, nullptr};
            int8_t is_buf[7] = {1, 1, 1, 0, 0, 0, 0};

            FUZZ_CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&fuzz_compute_bufsnap_task),
                                   "fuzz_crop_compute", op.crop_h, 1, 1, 1, 1, 1, 0,
                                   types, args, is_buf, host,
                                   halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(op.lane),
                                   2, deps) == 0);

            // Immediately retire both crops BEFORE waiting!
            FUZZ_CHECK(s.buffer_free_async(nullptr, &src_crop, 0, 2, deps) == 0);
            FUZZ_CHECK(s.buffer_free_async(nullptr, &dst_crop, 0, 2, deps) == 0);
            FUZZ_CHECK(src_crop.host == nullptr && dst_crop.host == nullptr);

            live[op.src0].last_id = deps[0];
            live[op.dst].last_id = deps[0];
            ref_poisoned[op.src0] = input_poisoned;
            ref_poisoned[op.dst] = input_poisoned;

            if (!input_poisoned) {
                for (int y = op.crop_y0; y < op.crop_y0 + op.crop_h; y++) {
                    for (int x = op.crop_x0; x < op.crop_x0 + op.crop_w; x++) {
                        int off = y * d.width + x;
                        uint32_t v = ref_data[op.src0][off];
                        ref_data[op.dst][off] = mix_vals(v, v, op.op_const, x, y);
                    }
                }
            }
            break;
        }

        case DagOpKind::FenceOrGate: {
            if (op.manual_gate && gate_threads.size() < 4) {
                halide_async_id_t gate_id = halide_async_id_ready;
                FUZZ_CHECK(s.fence_async(nullptr, nullptr, halide_async_flag_manual_signal, 1, &gate_id) == 0);
                FUZZ_CHECK(gate_id != halide_async_id_ready);

                // Join existing buffer dependency with the manual gate via virtual fence!
                halide_async_id_t join_deps[2] = {live[op.dst].last_id, gate_id};
                FUZZ_CHECK(s.fence_async(nullptr, op.serial ? nullptr : host,
                                         halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(op.lane),
                                         2, join_deps) == 0);
                FUZZ_CHECK(join_deps[0] == join_deps[1]);
                live[op.dst].last_id = join_deps[0];

                uint32_t delay_us = op.gate_delay_us;
                gate_threads.emplace_back([&s, gate_id, delay_us]() mutable {
                    if (delay_us > 0) {
                        std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
                    }
                    FUZZ_CHECK(s.signal_async(nullptr, 1, &gate_id) == 0);
                    FUZZ_CHECK(gate_id == halide_async_id_ready);
                });
            } else {
                halide_async_id_t join_deps[2] = {live[op.src0].last_id, live[op.dst].last_id};
                FUZZ_CHECK(s.fence_async(nullptr, op.serial ? nullptr : host,
                                         halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(op.lane),
                                         2, join_deps) == 0);
                FUZZ_CHECK(join_deps[0] == join_deps[1]);
                live[op.src0].last_id = join_deps[0];
                live[op.dst].last_id = join_deps[0];
                bool p = ref_poisoned[op.src0] || ref_poisoned[op.dst];
                ref_poisoned[op.src0] = p;
                ref_poisoned[op.dst] = p;
            }
            break;
        }

        case DagOpKind::ScratchAllocFree: {
            void *scratch = nullptr;
            halide_async_id_t id = live[op.dst].last_id;
            bool poisoned = ref_poisoned[op.dst];
            uint32_t mflags = halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(op.lane) |
                              (op.zero_init ? halide_async_malloc_zero_init : 0);
            FUZZ_CHECK(s.malloc_async(nullptr, op.scratch_elems * sizeof(uint32_t),
                                      &scratch, host, mflags, 1, &id) == 0);
            FUZZ_CHECK(scratch != nullptr);

            ScratchVerifyClosure sc{
                static_cast<uint32_t *>(scratch),
                op.scratch_elems,
                op.zero_init,
                poisoned ? &poisoned_exec_counter : &healthy_exec_counter};
            halide_type_t st_type(halide_type_struct, 0);
            st_type.info = sizeof(ScratchVerifyClosure);
            void *args[2] = {&sc, nullptr};
            int tiles = int((op.scratch_elems + 1023) / 1024);

            FUZZ_CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&fuzz_scratch_verify_task),
                                   "fuzz_scratch", tiles, 1, 1, 1, 1, 1, 0,
                                   &st_type, args, nullptr, host,
                                   halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(op.lane),
                                   1, &id) == 0);
            FUZZ_CHECK(s.free_async(nullptr, scratch, host, 0, 1, &id) == 0);
            live[op.dst].last_id = id;
            break;
        }

        case DagOpKind::MidFlightProbe: {
            bool done = false;
            int q_err = s.query_async(nullptr, live[op.src0].last_id, &done);
            if (!ref_poisoned[op.src0]) {
                FUZZ_CHECK(q_err == 0);
            }
            // Probe non-destructive copy of IDs so we don't drop poisoned status before final harvest!
            halide_async_id_t probe_ids[2] = {live[op.src0].last_id, live[op.src1].last_id};
            uint32_t wflags = op.wait_any ? halide_async_wait_any : halide_async_wait_all;
            int w_err = s.wait_async(nullptr, 2, probe_ids, wflags, op.timeout_ns);
            if (!ref_poisoned[op.src0] && !ref_poisoned[op.src1]) {
                FUZZ_CHECK(w_err == 0 || w_err == halide_error_code_async_timeout);
            }
            break;
        }
        }
    }

    for (auto &gt : gate_threads) {
        gt.join();
    }

    // Final verification & cleanup across all buffers:
    for (int b = 0; b < d.num_buffers; b++) {
        auto &lb = live[b];
        if (!ref_poisoned[b] && lb.buf.device_dirty()) {
            FUZZ_CHECK(s.buffer_copy_async(nullptr, &lb.buf, host, &lb.buf,
                                           halide_async_queue_transfer, 1, &lb.last_id) == 0);
        }

        int wait_err = s.wait_async(nullptr, 1, &lb.last_id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE);
        FUZZ_CHECK(lb.last_id == halide_async_id_ready);

        if (ref_poisoned[b]) {
            FUZZ_CHECK(wait_err < 0);
        } else {
            FUZZ_CHECK(wait_err == halide_error_code_success);
            const uint32_t *got = reinterpret_cast<const uint32_t *>(lb.buf.host);
            for (int i = 0; i < num_elems; i++) {
                if (got[i] != ref_data[b][i]) {
                    fprintf(stderr, "Buffer %d mismatch at elem %d: got %u, expected %u\n",
                            b, i, got[i], ref_data[b][i]);
                    FUZZ_CHECK(got[i] == ref_data[b][i]);
                }
            }
        }

        // Free any remaining device allocation, then host allocation!
        if (lb.buf.device != 0) {
            halide_async_id_t fid = halide_async_id_ready;
            FUZZ_CHECK(s.buffer_free_async(nullptr, &lb.buf, 0, 1, &fid) == 0);
            FUZZ_CHECK(s.wait_async(nullptr, 1, &fid, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);
        }
        if (lb.buf.host != nullptr) {
            halide_async_id_t fid = halide_async_id_ready;
            FUZZ_CHECK(s.buffer_free_async(nullptr, &lb.buf, 0, 1, &fid) == 0);
            FUZZ_CHECK(s.wait_async(nullptr, 1, &fid, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);
        }
    }

    // Critical invariant: no compute payload gated on a poisoned dependency may ever execute!
    FUZZ_CHECK(poisoned_exec_counter.load(std::memory_order_relaxed) == 0);

    // Next-run lane recovery check: even if lanes 0..4 saw poisoned tasks above,
    // a fresh independent submission on lane 0 MUST succeed cleanly!
    {
        uint32_t in_val = 7, out_val = 0;
        std::atomic<int> recovery_exec{0};
        ComputeStructClosure rc{&in_val, &in_val, &out_val, 1, 1, 1, 99, -1, 0, &recovery_exec};
        halide_type_t st_type(halide_type_struct, 0);
        st_type.info = sizeof(ComputeStructClosure);
        void *args[2] = {&rc, nullptr};
        halide_async_id_t rec_id = halide_async_id_ready;
        FUZZ_CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&fuzz_compute_struct_task),
                               "lane_recovery", 1, 1, 1, 1, 1, 1, 0,
                               &st_type, args, nullptr, host,
                               halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(0),
                               1, &rec_id) == 0);
        FUZZ_CHECK(s.wait_async(nullptr, 1, &rec_id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);
        FUZZ_CHECK(recovery_exec.load() == 1);
        FUZZ_CHECK(out_val == mix_vals(7, 7, 99, 0, 0));
    }
}

}  // namespace

FUZZ_TEST(async_runtime, FuzzingContext &fuzz) {
    Target target = get_jit_target_from_environment();
    if (target.arch == Target::WebAssembly && !target.has_feature(Target::WasmThreads)) {
        return 0;
    }

    ensure_watchdog_started();
    mark_progress();

    const RuntimeSyms &s = get_runtime_syms(target);

    int num_callers = fuzz.ConsumeIntegralInRange<int>(1, 3);
    bool do_pool_shutdown_after = (fuzz.ConsumeIntegralInRange<int>(0, 15) == 0);

    std::vector<FuzzDag> dags;
    dags.reserve(num_callers);
    {
        std::ostringstream combined_desc;
        for (int c = 0; c < num_callers; c++) {
            dags.push_back(generate_dag(fuzz));
            combined_desc << "--- Caller " << c << " ---\n"
                          << describe_dag(dags.back());
        }
        std::scoped_lock lock(g_diag_mutex);
        g_current_dag_desc = combined_desc.str();
    }

    static const int thread_counts[] = {1, 2, 3, 4, 8};
    int initial_threads = fuzz.PickValueInArray(thread_counts);
    int prev_threads = s.set_num_threads(initial_threads);

    std::atomic<int> callers_running{num_callers};
    std::vector<std::thread> caller_threads;
    caller_threads.reserve(num_callers);
    for (int c = 0; c < num_callers; c++) {
        caller_threads.emplace_back([&, c] {
            run_single_dag(s, dags[c]);
            mark_progress();
            callers_running.fetch_sub(1, std::memory_order_release);
        });
    }

    int keep_awake_held = 0;
    while (callers_running.load(std::memory_order_acquire) > 0) {
        int sleep_us = fuzz.ConsumeIntegralInRange<int>(0, 250);
        if (sleep_us > 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
        }
        switch (fuzz.ConsumeIntegralInRange<int>(0, 3)) {
        case 0:
            s.set_num_threads(fuzz.PickValueInArray(thread_counts));
            break;
        case 1:
            if (keep_awake_held < 2) {
                s.thread_pool_keep_awake(true);
                keep_awake_held++;
            }
            break;
        case 2:
            if (keep_awake_held > 0) {
                s.thread_pool_keep_awake(false);
                keep_awake_held--;
            }
            break;
        default:
            break;
        }
    }

    for (auto &t : caller_threads) {
        t.join();
    }
    while (keep_awake_held > 0) {
        s.thread_pool_keep_awake(false);
        keep_awake_held--;
    }

    if (do_pool_shutdown_after) {
        s.shutdown_thread_pool();
    }
    s.set_num_threads(prev_threads);

    // Every host and mock-GPU allocation must be retired with zero leaks!
    FUZZ_CHECK(g_live_host_allocs.load(std::memory_order_acquire) == 0);
    FUZZ_CHECK(g_live_gpu_allocs.load(std::memory_order_acquire) == 0);

    mark_progress();
    return 0;
}
