#include "Halide.h"

#ifndef WEAK
#define WEAK
#define HALIDE_TEST_DEFINED_WEAK 1
#endif
#ifndef ALWAYS_INLINE
#define ALWAYS_INLINE inline
#define HALIDE_TEST_DEFINED_ALWAYS_INLINE 1
#endif
#include "async_interface.h"
#ifdef HALIDE_TEST_DEFINED_WEAK
#undef WEAK
#undef HALIDE_TEST_DEFINED_WEAK
#endif
#ifdef HALIDE_TEST_DEFINED_ALWAYS_INLINE
#undef ALWAYS_INLINE
#undef HALIDE_TEST_DEFINED_ALWAYS_INLINE
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

using namespace Halide;
using Halide::Internal::JITSharedRuntime;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "%s:%d: Check failed: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                                 \
        }                                                                            \
    } while (0)

namespace {

struct AsyncRuntimeSyms {
    const halide_async_interface_t *(*host_interface_async)();
    int (*malloc_async)(void *, size_t, void **, const halide_async_interface_t *, uint32_t, int, halide_async_id_t *);
    int (*free_async)(void *, void *, const halide_async_interface_t *, uint32_t, int, halide_async_id_t *);
    int (*buffer_malloc_async)(void *, halide_buffer_t *, const halide_async_interface_t *, uint32_t, int, halide_async_id_t *);
    int (*buffer_free_async)(void *, halide_buffer_t *, uint32_t, int, halide_async_id_t *);
    int (*buffer_copy_async)(void *, halide_buffer_t *, const halide_async_interface_t *, halide_buffer_t *, uint32_t, int, halide_async_id_t *);
    int (*buffer_crop_async)(void *, const halide_buffer_t *, int, int, halide_buffer_t *, int, halide_async_id_t *);
    int (*buffer_wrap_native_async)(void *, halide_buffer_t *, uint64_t, const halide_async_interface_t *, int, halide_async_id_t *);
    int (*buffer_detach_native_async)(void *, halide_buffer_t *, int, halide_async_id_t *);
    int (*run_async)(void *, void *, const char *,
                     int, int, int, int, int, int, int,
                     const halide_type_t[], void *[], const int8_t[],
                     const halide_async_interface_t *, uint32_t, int, halide_async_id_t *);
    int (*fence_async)(void *, const halide_async_interface_t *, uint32_t, int, halide_async_id_t *);
    int (*signal_async)(void *, int, halide_async_id_t *);
    int (*query_async)(void *, halide_async_id_t, bool *);
    int (*wait_async)(void *, int, halide_async_id_t *, uint32_t, uint64_t);
    int (*set_num_threads)(int);
    void (*shutdown_thread_pool)();
};

template<typename Fn>
Fn lookup_sym(const Target &t, const char *name) {
    void *sym = JITSharedRuntime::find_symbol(t, name);
    CHECK(sym != nullptr);
    return reinterpret_cast<Fn>(sym);
}

AsyncRuntimeSyms load_syms(const Target &t) {
    // Ensure JITSharedRuntime is initialized for `t`.
    Var x;
    Func warmup;
    warmup(x) = x;
    warmup.compile_jit(t);

    AsyncRuntimeSyms s{};
    s.host_interface_async = lookup_sym<decltype(s.host_interface_async)>(t, "halide_host_interface_async");
    s.malloc_async = lookup_sym<decltype(s.malloc_async)>(t, "halide_malloc_async");
    s.free_async = lookup_sym<decltype(s.free_async)>(t, "halide_free_async");
    s.buffer_malloc_async = lookup_sym<decltype(s.buffer_malloc_async)>(t, "halide_buffer_malloc_async");
    s.buffer_free_async = lookup_sym<decltype(s.buffer_free_async)>(t, "halide_buffer_free_async");
    s.buffer_copy_async = lookup_sym<decltype(s.buffer_copy_async)>(t, "halide_buffer_copy_async");
    s.buffer_crop_async = lookup_sym<decltype(s.buffer_crop_async)>(t, "halide_buffer_crop_async");
    s.buffer_wrap_native_async = lookup_sym<decltype(s.buffer_wrap_native_async)>(t, "halide_buffer_wrap_native_async");
    s.buffer_detach_native_async = lookup_sym<decltype(s.buffer_detach_native_async)>(t, "halide_buffer_detach_native_async");
    s.run_async = lookup_sym<decltype(s.run_async)>(t, "halide_run_async");
    s.fence_async = lookup_sym<decltype(s.fence_async)>(t, "halide_fence_async");
    s.signal_async = lookup_sym<decltype(s.signal_async)>(t, "halide_signal_async");
    s.query_async = lookup_sym<decltype(s.query_async)>(t, "halide_query_async");
    s.wait_async = lookup_sym<decltype(s.wait_async)>(t, "halide_wait_async");
    s.set_num_threads = lookup_sym<decltype(s.set_num_threads)>(t, "halide_set_num_threads");
    s.shutdown_thread_pool = lookup_sym<decltype(s.shutdown_thread_pool)>(t, "halide_shutdown_thread_pool");
    return s;
}

struct ScaleAddClosure {
    const int32_t *in;
    int32_t *out;
    int32_t scale;
    int32_t bias;
    int32_t tile_size;
    int32_t total_elems;
};

extern "C" int scale_add_task(void * /*user_context*/, int idx, uint8_t *closure_bytes) {
    const auto *c = reinterpret_cast<const ScaleAddClosure *>(closure_bytes);
    int start = idx * c->tile_size;
    int end = std::min(start + c->tile_size, c->total_elems);
    for (int i = start; i < end; i++) {
        c->out[i] = c->in[i] * c->scale + c->bias;
    }
    return halide_error_code_success;
}

struct PackedBufferArgs {
    halide_buffer_t *src;
    halide_buffer_t *dst;
    int32_t addend;
};

extern "C" int buffer_arg_snapshot_task(void * /*user_context*/, int idx, uint8_t *closure_bytes) {
    const auto *args = reinterpret_cast<const PackedBufferArgs *>(closure_bytes);
    int32_t *src_ptr = reinterpret_cast<int32_t *>(args->src->host);
    int32_t *dst_ptr = reinterpret_cast<int32_t *>(args->dst->host);
    int w = args->dst->dim[0].extent;
    for (int x = 0; x < w; x++) {
        dst_ptr[idx * w + x] = src_ptr[idx * w + x] + args->addend;
    }
    return halide_error_code_success;
}

struct SerialAccumClosure {
    int32_t *seq_log;
    std::atomic<int> *cursor;
};

extern "C" int serial_order_task(void * /*user_context*/, int idx, uint8_t *closure_bytes) {
    auto *c = reinterpret_cast<SerialAccumClosure *>(closure_bytes);
    int pos = c->cursor->fetch_add(1, std::memory_order_relaxed);
    c->seq_log[pos] = idx;
    return halide_error_code_success;
}

struct PoisonTestClosure {
    std::atomic<int> *downstream_runs;
    int fail_on_idx;
};

extern "C" int failing_task(void * /*user_context*/, int idx, uint8_t *closure_bytes) {
    auto *c = reinterpret_cast<PoisonTestClosure *>(closure_bytes);
    if (idx == c->fail_on_idx) {
        return halide_error_code_requirement_failed;
    }
    return halide_error_code_success;
}

extern "C" int should_be_skipped_task(void * /*user_context*/, int /*idx*/, uint8_t *closure_bytes) {
    auto *c = reinterpret_cast<PoisonTestClosure *>(closure_bytes);
    c->downstream_runs->fetch_add(1, std::memory_order_relaxed);
    return halide_error_code_success;
}

// Helper that intentionally puts the closure AND halide_buffer_t descriptors on a
// short-lived stack frame and returns BEFORE the gated worker task can run!
HALIDE_NEVER_INLINE void enqueue_from_ephemeral_stack_frame(
    const AsyncRuntimeSyms &s,
    const halide_async_interface_t *host,
    int32_t *raw_in,
    int32_t *raw_out,
    int w,
    int h,
    halide_async_id_t *id) {

    halide_dimension_t in_dim[2] = {{0, w, 1, 0}, {0, h, w, 0}};
    halide_dimension_t out_dim[2] = {{0, w, 1, 0}, {0, h, w, 0}};
    halide_buffer_t stack_in = {};
    stack_in.host = reinterpret_cast<uint8_t *>(raw_in);
    stack_in.type = halide_type_of<int32_t>();
    stack_in.dimensions = 2;
    stack_in.dim = in_dim;

    halide_buffer_t stack_out = {};
    stack_out.host = reinterpret_cast<uint8_t *>(raw_out);
    stack_out.type = halide_type_of<int32_t>();
    stack_out.dimensions = 2;
    stack_out.dim = out_dim;

    int32_t addend = 42;
    halide_type_t arg_types[3] = {
        halide_type_of<void *>(),
        halide_type_of<void *>(),
        halide_type_of<int32_t>(),
    };
    void *args[4] = {&stack_in, &stack_out, &addend, nullptr};
    int8_t is_buf[3] = {1, 1, 0};

    CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&buffer_arg_snapshot_task),
                      "buffer_arg_snapshot_task",
                      h, 1, 1, 1, 1, 1, 0,
                      arg_types, args, is_buf, host, halide_async_queue_compute,
                      1, id) == halide_error_code_success);
}

HALIDE_NEVER_INLINE void clobber_caller_stack() {
    volatile uint64_t trash[128];
    for (int i = 0; i < 128; i++) {
        trash[i] = 0xDEADBEEFCAFEBABEULL ^ uint64_t(i);
    }
    (void)trash;
}

void test_target_async_feature() {
    Target base = get_host_target();
    CHECK(!base.has_feature(Target::Async));

    Target with_async = base.with_feature(Target::Async);
    CHECK(with_async.has_feature(Target::Async));

    std::string str = with_async.to_string();
    CHECK(str.find("-async") != std::string::npos);

    Target parsed(str);
    CHECK(parsed.has_feature(Target::Async));

    Target merged;
    CHECK(base.get_runtime_compatible_target(with_async, merged));
    CHECK(merged.has_feature(Target::Async));
}

// ============================================================================
// Mock GPU Backend Integration Test (verifies O(1) device_interface <-> async_interface
// resolution and non-blocking H->D, D1->Host->D2 bounce, and D->H orchestration)
// ============================================================================

void noop_module_ref() {
}

struct MockGpuBackend {
    halide_device_interface_impl_t sync_impl{};
    halide_device_interface_t sync_iface{};
    halide_async_interface_impl_t async_impl{};
    halide_async_interface_t async_iface{};
    const AsyncRuntimeSyms *syms = nullptr;
    int malloc_count = 0;
    int free_count = 0;
    int h2d_count = 0;
    int d2h_count = 0;
};

MockGpuBackend g_gpu_a;
MockGpuBackend g_gpu_b;

template<MockGpuBackend *B>
struct MockGpuOps {
    static int buffer_malloc_async(void * /*ctx*/, halide_buffer_t *buf, uint32_t /*flags*/,
                                   int count, halide_async_id_t *async_ids) {
        size_t bytes = buf->size_in_bytes();
        void *dev_mem = std::malloc(bytes > 0 ? bytes : 1);
        CHECK(dev_mem != nullptr);
        buf->device = reinterpret_cast<uint64_t>(dev_mem);
        buf->device_interface = &B->sync_iface;
        B->malloc_count++;
        return B->syms->fence_async(nullptr, nullptr, 0, count, async_ids);
    }

    static int buffer_free_async(void * /*ctx*/, halide_buffer_t *buf, uint32_t /*flags*/,
                                 int count, halide_async_id_t *async_ids) {
        int err = B->syms->wait_async(nullptr, count, async_ids, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE);
        if (buf->device != 0) {
            std::free(reinterpret_cast<void *>(buf->device));
            buf->device = 0;
            buf->device_interface = nullptr;
            B->free_count++;
        }
        buf->set_device_dirty(false);
        return err;
    }

    static int buffer_copy_async(void *ctx, halide_buffer_t *src,
                                 const halide_async_interface_t *dst_async_interface,
                                 halide_buffer_t *dst, uint32_t flags,
                                 int count, halide_async_id_t *async_ids) {
        const halide_async_interface_t *host = B->syms->host_interface_async();
        if (dst_async_interface == &B->async_iface) {
            if (src->device_interface != nullptr && src->device_interface != &B->sync_iface && src->device_dirty()) {
                return halide_error_code_incompatible_device_interface;
            }
            CHECK(src->host != nullptr && dst->device != 0);
            B->h2d_count++;
            halide_buffer_t dev_as_host = *dst;
            dev_as_host.host = reinterpret_cast<uint8_t *>(dst->device);
            dev_as_host.device = 0;
            dev_as_host.device_interface = nullptr;
            return B->syms->buffer_copy_async(ctx, src, host, &dev_as_host, flags, count, async_ids);
        }
        if (dst_async_interface == host && src->device_interface == &B->sync_iface) {
            CHECK(src->device != 0 && dst->host != nullptr);
            B->d2h_count++;
            halide_buffer_t dev_as_host = *src;
            dev_as_host.host = reinterpret_cast<uint8_t *>(src->device);
            dev_as_host.device = 0;
            dev_as_host.device_interface = nullptr;
            dev_as_host.set_device_dirty(false);
            return B->syms->buffer_copy_async(ctx, &dev_as_host, host, dst, flags, count, async_ids);
        }
        return halide_error_code_incompatible_device_interface;
    }
};

template<MockGpuBackend *B>
void init_mock_gpu(const AsyncRuntimeSyms &s) {
    *B = MockGpuBackend{};
    B->syms = &s;
    B->sync_impl.use_module = noop_module_ref;
    B->sync_impl.release_module = noop_module_ref;
    B->sync_impl.async_interface = &B->async_iface;
    B->sync_iface.impl = &B->sync_impl;

    B->async_impl.use_module = noop_module_ref;
    B->async_impl.release_module = noop_module_ref;
    B->async_impl.device_interface = &B->sync_iface;
    B->async_impl.buffer_malloc_async = &MockGpuOps<B>::buffer_malloc_async;
    B->async_impl.buffer_free_async = &MockGpuOps<B>::buffer_free_async;
    B->async_impl.buffer_copy_async = &MockGpuOps<B>::buffer_copy_async;

    B->async_iface = *s.host_interface_async();
    B->async_iface.impl = &B->async_impl;
}

void test_mock_gpu_heterogeneous_copies(const AsyncRuntimeSyms &s) {
    init_mock_gpu<&g_gpu_a>(s);
    init_mock_gpu<&g_gpu_b>(s);
    const halide_async_interface_t *host = s.host_interface_async();

    Halide::Runtime::Buffer<int32_t> buf_a(32, 16);
    Halide::Runtime::Buffer<int32_t> buf_b(32, 16);
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 32; x++) {
            buf_a(x, y) = y * 100 + x + 7;
            buf_b(x, y) = -1;
        }
    }
    buf_a.set_host_dirty(true);

    halide_async_id_t id = halide_async_id_ready;
    // 1) Host -> MockGPU_A (same-buffer copy_to_device + auto device malloc)
    CHECK(s.buffer_copy_async(nullptr, buf_a.raw_buffer(), &g_gpu_a.async_iface,
                              buf_a.raw_buffer(), halide_async_queue_transfer, 1, &id) == 0);
    CHECK(buf_a.raw_buffer()->device != 0);
    CHECK(!buf_a.host_dirty());
    CHECK(Halide::Runtime::Internal::buffer_device_async_interface(buf_a.raw_buffer()) == &g_gpu_a.async_iface);
    CHECK(Halide::Runtime::Internal::buffer_device_async_interface(buf_b.raw_buffer()) == nullptr);
    buf_a.set_device_dirty(true);  // Simulate GPU_A kernel writing to buf_a

    // Verify cropping a backend without buffer_crop_async cleanly returns device_crop_unsupported.
    halide_dimension_t bad_crop_dims[2] = {{0, 8, 1, 0}, {0, 8, 8, 0}};
    halide_buffer_t bad_crop{};
    bad_crop.type = halide_type_of<int32_t>();
    bad_crop.dimensions = 2;
    bad_crop.dim = bad_crop_dims;
    CHECK(s.buffer_crop_async(nullptr, buf_a.raw_buffer(), -1, 0, &bad_crop, 1, &id) ==
          halide_error_code_device_crop_unsupported);

    // 2) Cross-GPU MockGPU_A -> MockGPU_B: shared layer auto-allocates on GPU_B and
    //    chains MockGPU_A -> Host -> MockGPU_B via clobbered `id`!
    CHECK(s.buffer_copy_async(nullptr, buf_a.raw_buffer(), &g_gpu_b.async_iface,
                              buf_b.raw_buffer(), halide_async_queue_transfer, 1, &id) == 0);
    CHECK(buf_b.raw_buffer()->device != 0);
    CHECK(buf_b.device_dirty() && !buf_b.host_dirty());

    // Zero out buf_b's host memory before D2H to prove step 3 reads from GPU_B's device allocation!
    CHECK(s.wait_async(nullptr, 1, &id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);
    std::memset(buf_b.data(), 0, buf_b.size_in_bytes());

    // 3) MockGPU_B -> Host (same-buffer copy_to_host)
    CHECK(s.buffer_copy_async(nullptr, buf_b.raw_buffer(), host,
                              buf_b.raw_buffer(), halide_async_queue_transfer, 1, &id) == 0);
    CHECK(!buf_b.device_dirty());

    // 4) Retire both device allocations via buffer_free_async (resolved from buf->device_interface!)
    CHECK(s.buffer_free_async(nullptr, buf_a.raw_buffer(), 0, 1, &id) == 0);
    CHECK(s.buffer_free_async(nullptr, buf_b.raw_buffer(), 0, 1, &id) == 0);
    CHECK(s.wait_async(nullptr, 1, &id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);

    CHECK(g_gpu_a.malloc_count == 1 && g_gpu_a.h2d_count == 1 && g_gpu_a.d2h_count == 1 && g_gpu_a.free_count == 1);
    CHECK(g_gpu_b.malloc_count == 1 && g_gpu_b.h2d_count == 1 && g_gpu_b.d2h_count == 1 && g_gpu_b.free_count == 1);
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 32; x++) {
            CHECK(buf_b(x, y) == y * 100 + x + 7);
        }
    }
}

void test_buffer_device_async_interface() {
    using Halide::Runtime::Internal::buffer_device_async_interface;

    halide_async_interface_t async_iface{};
    halide_device_interface_impl_t impl{};
    halide_device_interface_t dev_iface{};
    halide_buffer_t buf{};

    CHECK(buffer_device_async_interface(nullptr) == nullptr);

    // No device allocation: never resolves to a device backend, even with a
    // device_interface attached.
    impl.async_interface = &async_iface;
    dev_iface.impl = &impl;
    buf.device_interface = &dev_iface;
    CHECK(buffer_device_async_interface(&buf) == nullptr);

    // Device allocation with no device_interface.
    buf.device = 1;
    buf.device_interface = nullptr;
    CHECK(buffer_device_async_interface(&buf) == nullptr);

    // device_interface with no impl.
    buf.device_interface = &dev_iface;
    dev_iface.impl = nullptr;
    CHECK(buffer_device_async_interface(&buf) == nullptr);

    // Backend without an async interface.
    dev_iface.impl = &impl;
    impl.async_interface = nullptr;
    CHECK(buffer_device_async_interface(&buf) == nullptr);

    impl.async_interface = &async_iface;
    CHECK(buffer_device_async_interface(&buf) == &async_iface);
}

void run_suite_with_threads(const AsyncRuntimeSyms &s, int num_threads) {
    s.shutdown_thread_pool();
    s.set_num_threads(num_threads);

    const halide_async_interface_t *host = s.host_interface_async();
    CHECK(host != nullptr);

    // 1. True non-blocking enqueue, manual gate signaling, timeout, and stack-frame safety.
    {
        constexpr int W = 32, H = 16;
        std::vector<int32_t> in(W * H), out(W * H, -1);
        for (int i = 0; i < W * H; i++) {
            in[i] = i * 3;
        }

        halide_async_id_t id = halide_async_id_ready;
        CHECK(s.fence_async(nullptr, nullptr, halide_async_flag_manual_signal, 1, &id) == 0);
        CHECK(id != halide_async_id_ready);
        halide_async_id_t gate_id = id;

        enqueue_from_ephemeral_stack_frame(s, host, in.data(), out.data(), W, H, &id);
        clobber_caller_stack();

        // Because gate_id hasn't been signaled yet, `id` must still be pending!
        CHECK(id != gate_id && id != halide_async_id_ready);
        bool done = true;
        CHECK(s.query_async(nullptr, id, &done) == 0 && !done);
        CHECK(s.wait_async(nullptr, 1, &id, halide_async_wait_all, /*timeout_ns=*/0) ==
              halide_error_code_async_timeout);
        CHECK(s.wait_async(nullptr, 1, &id, halide_async_wait_all, /*timeout_ns=*/1000000ULL) ==
              halide_error_code_async_timeout);
        CHECK(id != halide_async_id_ready);

        // Release the manual gate and wait for completion.
        CHECK(s.signal_async(nullptr, 1, &gate_id) == 0);
        CHECK(gate_id == halide_async_id_ready);

        CHECK(s.wait_async(nullptr, 1, &id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);
        CHECK(id == halide_async_id_ready);

        for (int i = 0; i < W * H; i++) {
            CHECK(out[i] == in[i] + 42);
        }
    }

    // 2. Multi-lane Diamond DAG + clobber-all + wait_any + async zero-init & deferred free.
    {
        constexpr int N = 20000;  // >64 KB so zero-init exercises multi-chunk parallel memset
        void *raw_a = nullptr;
        void *raw_b = nullptr;
        void *raw_c = nullptr;

        halide_async_id_t id_a = halide_async_id_ready;
        halide_async_id_t id_b = halide_async_id_ready;

        CHECK(s.malloc_async(nullptr, N * sizeof(int32_t), &raw_a, host,
                             halide_async_malloc_zero_init | halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(0),
                             1, &id_a) == 0);
        CHECK(s.malloc_async(nullptr, N * sizeof(int32_t), &raw_b, host,
                             halide_async_malloc_zero_init | halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(1),
                             1, &id_b) == 0);
        CHECK(raw_a != nullptr && raw_b != nullptr);

        // Compute branch A on lane 0: a[i] = 0 * 2 + 5 = 5
        ScaleAddClosure ca{reinterpret_cast<int32_t *>(raw_a), reinterpret_cast<int32_t *>(raw_a), 2, 5, 256, N};
        halide_type_t st_type(halide_type_struct, 0);
        st_type.info = sizeof(ScaleAddClosure);
        void *ca_args[2] = {&ca, nullptr};
        CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&scale_add_task), "branch_a",
                          (N + 255) / 256, 1, 1, 1, 1, 1, 0, &st_type, ca_args, nullptr,
                          host, halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(0), 1, &id_a) == 0);

        // Compute branch B on lane 1: b[i] = 0 * 3 + 7 = 7
        ScaleAddClosure cb{reinterpret_cast<int32_t *>(raw_b), reinterpret_cast<int32_t *>(raw_b), 3, 7, 256, N};
        void *cb_args[2] = {&cb, nullptr};
        CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&scale_add_task), "branch_b",
                          (N + 255) / 256, 1, 1, 1, 1, 1, 0, &st_type, cb_args, nullptr,
                          host, halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(1), 1, &id_b) == 0);

        // Join both lanes into C on lane 2 using clobber-all (count = 2).
        halide_async_id_t join_ids[2] = {id_a, id_b};
        CHECK(s.malloc_async(nullptr, N * sizeof(int32_t), &raw_c, host,
                             halide_async_flag_none, 2, join_ids) == 0);
        CHECK(join_ids[0] == join_ids[1]);

        ScaleAddClosure cc{reinterpret_cast<int32_t *>(raw_a), reinterpret_cast<int32_t *>(raw_c), 10, 3, 256, N};
        void *cc_args[2] = {&cc, nullptr};
        CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&scale_add_task), "join_c",
                          (N + 255) / 256, 1, 1, 1, 1, 1, 0, &st_type, cc_args, nullptr,
                          host, halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(2), 2, join_ids) == 0);
        CHECK(join_ids[0] == join_ids[1] && join_ids[0] != halide_async_id_ready);

        // Immediately enqueue deferred frees for raw_a and raw_b BEFORE waiting!
        CHECK(s.free_async(nullptr, raw_a, host, 0, 2, join_ids) == 0);
        CHECK(s.free_async(nullptr, raw_b, host, 0, 2, join_ids) == 0);

        // Test wait_any with one pending manual gate and our active join_ids[0].
        halide_async_id_t never_signaled = halide_async_id_ready;
        CHECK(s.fence_async(nullptr, nullptr, halide_async_flag_manual_signal, 1, &never_signaled) == 0);
        halide_async_id_t any_list[2] = {never_signaled, join_ids[0]};
        CHECK(s.wait_async(nullptr, 2, any_list, halide_async_wait_any, HALIDE_ASYNC_WAIT_INFINITE) == 0);
        CHECK(any_list[0] == never_signaled);
        CHECK(any_list[1] == halide_async_id_ready);
        CHECK(s.signal_async(nullptr, 1, &never_signaled) == 0);

        CHECK(s.wait_async(nullptr, 2, join_ids, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);
        CHECK(join_ids[0] == halide_async_id_ready && join_ids[1] == halide_async_id_ready);

        const int32_t *c_vals = reinterpret_cast<const int32_t *>(raw_c);
        for (int i = 0; i < N; i++) {
            CHECK(c_vals[i] == 53);  // 5 * 10 + 3
        }

        halide_async_id_t free_c_id = halide_async_id_ready;
        CHECK(s.free_async(nullptr, raw_c, host, 0, 1, &free_c_id) == 0);
    }

    // 3. Serial CPU execution flag (`halide_async_cpu_serial`).
    {
        constexpr int K = 64;
        std::vector<int32_t> seq_log(K, -1);
        std::atomic<int> cursor{0};
        SerialAccumClosure sc{seq_log.data(), &cursor};
        halide_type_t st_type(halide_type_struct, 0);
        st_type.info = sizeof(SerialAccumClosure);
        void *args[2] = {&sc, nullptr};

        halide_async_id_t id = halide_async_id_ready;
        CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&serial_order_task), "serial_check",
                          K, 1, 1, 1, 1, 1, 0, &st_type, args, nullptr,
                          host, halide_async_queue_compute | halide_async_cpu_serial, 1, &id) == 0);
        CHECK(s.wait_async(nullptr, 1, &id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);
        for (int i = 0; i < K; i++) {
            CHECK(seq_log[i] == i);
        }
    }

    // 4. Buffer malloc, crop, slice, strided buffer_copy_async, wrap/detach, and crop retirement.
    {
        Halide::Runtime::Buffer<int32_t> parent(nullptr, 16, 12, 4);
        halide_async_id_t id = halide_async_id_ready;
        CHECK(s.buffer_malloc_async(nullptr, parent.raw_buffer(), host, halide_async_malloc_zero_init, 1, &id) == 0);
        CHECK(s.wait_async(nullptr, 1, &id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);
        CHECK(parent.data() != nullptr);

        for (int z = 0; z < 4; z++) {
            for (int y = 0; y < 12; y++) {
                for (int x = 0; x < 16; x++) {
                    CHECK(parent(x, y, z) == 0);
                    parent(x, y, z) = z * 1000 + y * 10 + x;
                }
            }
        }
        parent.set_host_dirty(true);

        // 3D crop: [4..11, 2..9, 1..2]
        halide_dimension_t crop_dims[3] = {
            {4, 8, parent.raw_buffer()->dim[0].stride, 0},
            {2, 8, parent.raw_buffer()->dim[1].stride, 0},
            {1, 2, parent.raw_buffer()->dim[2].stride, 0},
        };
        halide_buffer_t crop_buf = {};
        crop_buf.type = halide_type_of<int32_t>();
        crop_buf.dimensions = 3;
        crop_buf.dim = crop_dims;

        CHECK(s.buffer_crop_async(nullptr, parent.raw_buffer(), -1, 0, &crop_buf, 1, &id) == 0);
        CHECK(crop_buf.host != nullptr);

        // Copy cropped strided view into a contiguous destination buffer asynchronously!
        halide_dimension_t dst_dims[3] = {{4, 8, 1, 0}, {2, 8, 8, 0}, {1, 2, 64, 0}};
        halide_buffer_t dst_buf = {};
        dst_buf.type = halide_type_of<int32_t>();
        dst_buf.dimensions = 3;
        dst_buf.dim = dst_dims;
        CHECK(s.buffer_malloc_async(nullptr, &dst_buf, host, 0, 1, &id) == 0);
        CHECK(s.buffer_copy_async(nullptr, &crop_buf, host, &dst_buf, halide_async_queue_transfer, 1, &id) == 0);

        // Retire crop_buf BEFORE waiting: must clear crop_buf.host without freeing parent!
        CHECK(s.buffer_free_async(nullptr, &crop_buf, 0, 1, &id) == 0);
        CHECK(crop_buf.host == nullptr);

        // 3D -> 2D slice at z = 2 (slice_dim = 2, slice_pos = 2)
        halide_dimension_t slice_dims[2] = {
            {0, 16, parent.raw_buffer()->dim[0].stride, 0},
            {0, 12, parent.raw_buffer()->dim[1].stride, 0},
        };
        halide_buffer_t slice_buf = {};
        slice_buf.type = halide_type_of<int32_t>();
        slice_buf.dimensions = 2;
        slice_buf.dim = slice_dims;
        CHECK(s.buffer_crop_async(nullptr, parent.raw_buffer(), 2, 2, &slice_buf, 1, &id) == 0);

        CHECK(s.wait_async(nullptr, 1, &id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);

        const int32_t *dst_vals = reinterpret_cast<const int32_t *>(dst_buf.host);
        for (int z = 0; z < 2; z++) {
            for (int y = 0; y < 8; y++) {
                for (int x = 0; x < 8; x++) {
                    CHECK(dst_vals[z * 64 + y * 8 + x] == (z + 1) * 1000 + (y + 2) * 10 + (x + 4));
                }
            }
        }
        const int32_t *slice_vals = reinterpret_cast<const int32_t *>(slice_buf.host);
        CHECK(slice_vals[3 * 16 + 5] == 2 * 1000 + 3 * 10 + 5);

        CHECK(s.buffer_free_async(nullptr, &slice_buf, 0, 1, &id) == 0);
        CHECK(s.buffer_free_async(nullptr, &dst_buf, 0, 1, &id) == 0);
        CHECK(s.buffer_free_async(nullptr, parent.raw_buffer(), 0, 1, &id) == 0);
        CHECK(s.wait_async(nullptr, 1, &id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);

        // Native pointer wrap & detach: must never free caller's vector.
        std::vector<int32_t> external_mem(64, 99);
        halide_dimension_t wrap_dim[1] = {{0, 64, 1, 0}};
        halide_buffer_t wrap_buf = {};
        wrap_buf.type = halide_type_of<int32_t>();
        wrap_buf.dimensions = 1;
        wrap_buf.dim = wrap_dim;
        CHECK(s.buffer_wrap_native_async(nullptr, &wrap_buf,
                                         reinterpret_cast<uint64_t>(external_mem.data()), host, 1, &id) == 0);
        CHECK(reinterpret_cast<int32_t *>(wrap_buf.host) == external_mem.data());
        CHECK(s.buffer_detach_native_async(nullptr, &wrap_buf, 1, &id) == 0);
        CHECK(wrap_buf.host == nullptr);
        CHECK(external_mem[0] == 99);
    }

    // 5. Async error poisoning: skips downstream compute while retiring memory without deadlock.
    {
        void *temp_mem = nullptr;
        halide_async_id_t id = halide_async_id_ready;
        CHECK(s.malloc_async(nullptr, 4096, &temp_mem, host, 0, 1, &id) == 0);

        std::atomic<int> downstream_runs{0};
        PoisonTestClosure pc{&downstream_runs, /*fail_on_idx=*/3};
        halide_type_t st_type(halide_type_struct, 0);
        st_type.info = sizeof(PoisonTestClosure);
        void *args[2] = {&pc, nullptr};

        // Submit failing task on lane 7, followed by dependent task on lane 8, followed by free_async!
        CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&failing_task), "failing_task",
                          8, 1, 1, 1, 1, 1, 0, &st_type, args, nullptr,
                          host, halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(7), 1, &id) == 0);
        CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&should_be_skipped_task), "skipped_task",
                          8, 1, 1, 1, 1, 1, 0, &st_type, args, nullptr,
                          host, halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(8), 1, &id) == 0);
        CHECK(s.free_async(nullptr, temp_mem, host, 0, 1, &id) == 0);

        int wait_err = s.wait_async(nullptr, 1, &id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE);
        CHECK(wait_err == halide_error_code_requirement_failed);
        CHECK(id == halide_async_id_ready);
        CHECK(downstream_runs.load() == 0);
    }
}

}  // namespace

int main(int argc, char **argv) {
    Target t = get_jit_target_from_environment();
    if (t.arch == Target::WebAssembly && !t.has_feature(Target::WasmThreads)) {
        printf("[SKIP] Multi-threaded async gate test requires threads.\n");
        return 0;
    }

    test_target_async_feature();
    test_buffer_device_async_interface();

    AsyncRuntimeSyms s = load_syms(t);

    // Run full test suite both under HL_NUM_THREADS=1 (single worker edge case!)
    // and multi-threaded (4 threads).
    run_suite_with_threads(s, 1);
    run_suite_with_threads(s, 4);
    test_mock_gpu_heterogeneous_copies(s);

    // Verify clean thread-pool shutdown while async jobs are actively in flight.
    const halide_async_interface_t *host = s.host_interface_async();
    std::vector<int32_t> in(4096, 2), out(4096, 0);
    ScaleAddClosure c{in.data(), out.data(), 5, 1, 64, 4096};
    halide_type_t st_type(halide_type_struct, 0);
    st_type.info = sizeof(ScaleAddClosure);
    void *args[2] = {&c, nullptr};
    halide_async_id_t id = halide_async_id_ready;
    for (int i = 0; i < 8; i++) {
        CHECK(s.run_async(nullptr, reinterpret_cast<void *>(&scale_add_task), "shutdown_drain",
                          64, 1, 1, 1, 1, 1, 0, &st_type, args, nullptr,
                          host, halide_async_queue_compute | HALIDE_ASYNC_QUEUE_LANE(i), 1, &id) == 0);
    }
    s.shutdown_thread_pool();
    CHECK(s.wait_async(nullptr, 1, &id, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) == 0);
    for (int i = 0; i < 4096; i++) {
        CHECK(out[i] == 11);
    }

    printf("Success!\n");
    return 0;
}
