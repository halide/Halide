#include "HalideRuntime.h"
#include "async_interface.h"
#include "async_timeline.h"
#include "cpu_work_async.h"
#include "device_buffer_utils.h"
#include "printer.h"
#include "runtime_atomics.h"
#include "scoped_mutex_lock.h"

namespace Halide {
namespace Runtime {
namespace Internal {

namespace {

struct UseAsyncModule final {
    const halide_async_interface_t *const iface;

    explicit UseAsyncModule(const halide_async_interface_t *iface) : iface(iface) {
        if (iface != nullptr && iface->impl != nullptr && iface->impl->use_module != nullptr) {
            iface->impl->use_module();
        }
    }

    ~UseAsyncModule() {
        if (iface != nullptr && iface->impl != nullptr && iface->impl->release_module != nullptr) {
            iface->impl->release_module();
        }
    }
};

ALWAYS_INLINE const halide_async_interface_t *resolve_buffer_interface_async(const halide_buffer_t *buf) {
    const halide_async_interface_t *iface = buffer_device_async_interface(buf);
    return iface != nullptr ? iface : halide_host_interface_async();
}

ALWAYS_INLINE int validate_buffer_async(void *user_context, const halide_buffer_t *buf, const char *routine) {
    if (buf == nullptr) {
        return halide_error_buffer_is_null(user_context, routine);
    }
    const bool device_interface_set = (buf->device_interface != nullptr);
    const bool device_set = (buf->device != 0);
    if (device_set && !device_interface_set) {
        return halide_error_no_device_interface(user_context);
    }
    if (device_interface_set && !device_set) {
        return halide_error_device_interface_no_device(user_context);
    }
    if (buf->host_dirty() && buf->device_dirty()) {
        return halide_error_host_and_device_dirty(user_context);
    }
    return halide_error_code_success;
}

}  // namespace

constexpr uint32_t num_cpu_lanes = 256;

struct HostAsyncState {
    halide_mutex mutex;
    uint16_t compute_slots[num_cpu_lanes];
    uint16_t transfer_slots[num_cpu_lanes];
};

WEAK HostAsyncState host_async_state = {};

WEAK int get_or_create_host_lane_slot(void *user_context, uint32_t flags, TimelineSlot **out_slot) {
    const bool is_transfer = (flags & halide_async_queue_transfer) != 0;
    const uint32_t lane = HALIDE_ASYNC_QUEUE_LANE_GET(flags);
    uint16_t *table = is_transfer ? host_async_state.transfer_slots : host_async_state.compute_slots;

    uint16_t existing = 0;
    Synchronization::atomic_load_acquire(&table[lane], &existing);
    if (existing != 0) {
        *out_slot = get_timeline_slot(existing);
        return (*out_slot != nullptr) ? halide_error_code_success : halide_error_code_internal_error;
    }

    ScopedMutexLock guard(&host_async_state.mutex);
    if (table[lane] != 0) {
        *out_slot = get_timeline_slot(table[lane]);
        return (*out_slot != nullptr) ? halide_error_code_success : halide_error_code_internal_error;
    }

    TimelineSlot *slot = nullptr;
    int err = allocate_timeline_slot(user_context, halide_host_interface_async(),
                                     /*backend_ctx=*/nullptr, /*ops=*/nullptr,
                                     /*is_virtual_pool_slot=*/false, &slot);
    if (err != halide_error_code_success) {
        return err;
    }
    uint16_t idx = slot->slot_index;
    Synchronization::atomic_store_release(&table[lane], &idx);
    *out_slot = slot;
    return halide_error_code_success;
}

enum class CpuAsyncOp : uint8_t {
    Run = 0,
    Copy = 1,
    MemsetZero = 2,
    Fence = 3,
};

constexpr size_t parallel_memset_chunk_bytes = 65536;

struct alignas(16) AsyncCpuNode {
    int32_t ref_count;
    int32_t pending_deps;
    int32_t first_error;
    CpuAsyncOp op;
    bool serial;
    uint16_t out_slot;
    // 64-bit members are explicitly 8-byte aligned; see the comment above
    // AsyncContinuation in async_timeline.h.
    alignas(8) uint64_t out_seq;
    void *user_context;
    const halide_async_interface_t *async_interface;

    work pool_work;

    halide_task_t task_fn;
    int total_tiles;

    void *memset_ptr;
    size_t memset_bytes;

    alignas(8) device_copy copy_desc;
    alignas(8) uint64_t copy_outer_slice_count;
    int copy_outer_dim;
    halide_buffer_t *msan_dst_buf;

    size_t closure_offset;
    size_t closure_size;
    int num_explicit_deps;

    ALWAYS_INLINE AsyncContinuation *edges() {
        return (AsyncContinuation *)(this + 1);
    }

    ALWAYS_INLINE uint8_t *closure_ptr() {
        return closure_size > 0 ? ((uint8_t *)this + closure_offset) : nullptr;
    }
};

ALWAYS_INLINE void retain_cpu_node(AsyncCpuNode *node) {
    Synchronization::atomic_add_fetch_sequentially_consistent(&node->ref_count, 1);
}

WEAK void release_cpu_node(AsyncCpuNode *node) {
    int32_t rem = Synchronization::atomic_sub_fetch_sequentially_consistent(&node->ref_count, 1);
    if (rem == 0) {
        const halide_async_interface_t *async_interface = node->async_interface;
        free(node);
        if (async_interface != nullptr && async_interface->impl != nullptr &&
            async_interface->impl->release_module != nullptr) {
            async_interface->impl->release_module();
        }
    }
}

WEAK int execute_cpu_node_tile(void *user_context, int idx, uint8_t *closure) {
    AsyncCpuNode *node = (AsyncCpuNode *)closure;
    switch (node->op) {
    case CpuAsyncOp::Run:
        return halide_do_task(user_context, node->task_fn, idx, node->closure_ptr());

    case CpuAsyncOp::MemsetZero: {
        size_t offset = size_t(idx) * parallel_memset_chunk_bytes;
        if (offset < node->memset_bytes) {
            size_t rem = node->memset_bytes - offset;
            size_t len = rem < parallel_memset_chunk_bytes ? rem : parallel_memset_chunk_bytes;
            memset((uint8_t *)node->memset_ptr + offset, 0, len);
        }
        return halide_error_code_success;
    }

    case CpuAsyncOp::Copy: {
        if (node->copy_desc.src != node->copy_desc.dst) {
            if (node->copy_outer_dim >= 0 && node->copy_outer_slice_count > 1) {
                int d = node->copy_outer_dim;
                int64_t src_off = int64_t(node->copy_desc.src_begin) +
                                  int64_t(idx) * int64_t(node->copy_desc.src_stride_bytes[d]);
                int64_t dst_off = int64_t(node->copy_desc.dst_begin) +
                                  int64_t(idx) * int64_t(node->copy_desc.dst_stride_bytes[d]);
                copy_memory_helper(node->copy_desc, d - 1, src_off, dst_off);
            } else {
                copy_memory(node->copy_desc, user_context);
            }
        }
        return halide_error_code_success;
    }

    case CpuAsyncOp::Fence:
        return halide_error_code_success;
    }
    return halide_error_code_success;
}

WEAK int execute_cpu_node_serial_loop(void *user_context, int min, int extent,
                                      uint8_t *closure, void * /*task_parent*/) {
    for (int i = min; i < min + extent; i++) {
        int err = execute_cpu_node_tile(user_context, i, closure);
        if (err != halide_error_code_success) {
            return err;
        }
    }
    return halide_error_code_success;
}

WEAK void cpu_node_work_complete_cb(void *ctx, int exit_status) {
    AsyncCpuNode *node = (AsyncCpuNode *)ctx;
    if (exit_status == halide_error_code_success &&
        node->op == CpuAsyncOp::Copy &&
        node->msan_dst_buf != nullptr) {
        (void)halide_msan_annotate_buffer_is_initialized(node->user_context, node->msan_dst_buf);
    }
    timeline_complete_seq(node->user_context, node->out_slot, node->out_seq, exit_status);
    release_cpu_node(node);
}

WEAK void dispatch_cpu_node(AsyncCpuNode *node) {
    int32_t upstream_err = halide_error_code_success;
    Synchronization::atomic_load_acquire(&node->first_error, &upstream_err);
    if (upstream_err != halide_error_code_success) {
        // Upstream timeline is poisoned: skip compute/copy/memset payload,
        // propagate error code onto our timeline, and advance completed_seq
        // so downstream waiters never deadlock.
        timeline_complete_seq(node->user_context, node->out_slot, node->out_seq, upstream_err);
        return;
    }

    if (node->op == CpuAsyncOp::Fence || node->total_tiles <= 0) {
        timeline_complete_seq(node->user_context, node->out_slot, node->out_seq, halide_error_code_success);
        return;
    }

    retain_cpu_node(node);
    memset(&node->pool_work, 0, sizeof(work));
    if (node->serial) {
        node->pool_work.task.fn = execute_cpu_node_serial_loop;
        node->pool_work.task.serial = true;
    } else {
        node->pool_work.task_fn = execute_cpu_node_tile;
        node->pool_work.task.serial = false;
    }
    node->pool_work.task.min = 0;
    node->pool_work.task.extent = node->total_tiles;
    node->pool_work.task.closure = (uint8_t *)node;
    node->pool_work.task.name = "halide_async_cpu_node";
    node->pool_work.complete_async_fn = cpu_node_work_complete_cb;
    node->pool_work.complete_async_ctx = node;

    halide_enqueue_cpu_work_async(node->user_context, &node->pool_work);
}

WEAK void cpu_node_dep_continuation_cb(void * /*user_context*/, void *ctx, int error_code) {
    AsyncCpuNode *node = (AsyncCpuNode *)ctx;
    if (error_code != halide_error_code_success) {
        int32_t expected = halide_error_code_success;
        Synchronization::atomic_cas_strong_sequentially_consistent(&node->first_error, &expected, &error_code);
    }
    int32_t rem = Synchronization::atomic_sub_fetch_sequentially_consistent(&node->pending_deps, 1);
    if (rem == 0) {
        dispatch_cpu_node(node);
    }
    release_cpu_node(node);
}

WEAK void cpu_node_lane_order_continuation_cb(void * /*user_context*/, void *ctx, int /*error_code*/) {
    AsyncCpuNode *node = (AsyncCpuNode *)ctx;
    int32_t rem = Synchronization::atomic_sub_fetch_sequentially_consistent(&node->pending_deps, 1);
    if (rem == 0) {
        dispatch_cpu_node(node);
    }
    release_cpu_node(node);
}

WEAK int submit_cpu_node(void *user_context,
                         uint32_t flags,
                         int count,
                         halide_async_id_t *async_ids,
                         size_t closure_bytes,
                         AsyncCpuNode **out_node,
                         TimelineSlot **out_lane_slot,
                         halide_async_id_t *unique_deps,
                         int *out_num_deps) {
    int num_unique = 0;
    int err = collect_unique_dependencies(count, async_ids, unique_deps, &num_unique);
    if (err != halide_error_code_success) {
        return err;
    }
    int num_explicit = num_unique;

    TimelineSlot *lane_slot = nullptr;
    err = get_or_create_host_lane_slot(user_context, flags, &lane_slot);
    if (err != halide_error_code_success) {
        return err;
    }

    uint64_t out_seq = 0;
    halide_async_id_t prev_lane_id = halide_async_id_ready;
    halide_async_id_t out_id = halide_async_id_ready;
    {
        ScopedMutexLock guard(&lane_slot->lock);
        out_seq = lane_slot->next_seq + 1;
        store_u64_release_locked(&lane_slot->next_seq, out_seq);
        prev_lane_id = lane_slot->last_submitted_id;
        out_id = make_timeline_id(lane_slot->slot_index, out_seq);
        lane_slot->last_submitted_id = out_id;
    }

    // Enforce in-order execution within the same (queue_kind, lane) timeline
    // without propagating errors from unrelated earlier runs on this lane.
    if (prev_lane_id != halide_async_id_ready) {
        bool already_explicit = false;
        for (int i = 0; i < num_explicit; i++) {
            if (unique_deps[i] == prev_lane_id) {
                already_explicit = true;
                break;
            }
        }
        if (!already_explicit) {
            unique_deps[num_unique++] = prev_lane_id;
        }
    }

    size_t edges_bytes = size_t(num_unique) * sizeof(AsyncContinuation);
    size_t closure_offset = align_up(sizeof(AsyncCpuNode) + edges_bytes, size_t(16));
    size_t total_alloc = closure_offset + closure_bytes;

    AsyncCpuNode *node = (AsyncCpuNode *)malloc(total_alloc);
    if (node == nullptr) {
        int oom = halide_error_out_of_memory(user_context);
        timeline_complete_seq(user_context, lane_slot->slot_index, out_seq, oom);
        return oom;
    }
    memset(node, 0, closure_offset);
    node->ref_count = 1;     // Held by caller until launch_submitted_cpu_node finishes
    node->pending_deps = 1;  // Setup hold until all dependency edges are wired
    node->first_error = halide_error_code_success;
    node->out_slot = lane_slot->slot_index;
    node->out_seq = out_seq;
    node->user_context = user_context;
    node->async_interface = halide_host_interface_async();
    node->closure_offset = closure_offset;
    node->closure_size = closure_bytes;
    node->num_explicit_deps = num_explicit;
    if (node->async_interface->impl->use_module != nullptr) {
        node->async_interface->impl->use_module();
    }

    *out_node = node;
    *out_lane_slot = lane_slot;
    *out_num_deps = num_unique;
    return halide_error_code_success;
}

WEAK void launch_submitted_cpu_node(void *user_context,
                                    AsyncCpuNode *node,
                                    const halide_async_id_t *unique_deps,
                                    int num_deps,
                                    int count,
                                    halide_async_id_t *async_ids) {
    AsyncContinuation *edges = node->edges();
    for (int i = 0; i < num_deps; i++) {
        const bool is_explicit = (i < node->num_explicit_deps);
        edges[i].fn = is_explicit ? cpu_node_dep_continuation_cb : cpu_node_lane_order_continuation_cb;
        edges[i].user_context = user_context;
        edges[i].ctx = node;

        retain_cpu_node(node);
        Synchronization::atomic_add_fetch_sequentially_consistent(&node->pending_deps, 1);

        bool attached = false;
        int done_err = halide_error_code_success;
        timeline_attach_or_check(user_context, unique_deps[i], &edges[i], &attached, &done_err);
        if (!attached) {
            if (is_explicit && done_err != halide_error_code_success) {
                int32_t expected = halide_error_code_success;
                Synchronization::atomic_cas_strong_sequentially_consistent(&node->first_error, &expected, &done_err);
            }
            Synchronization::atomic_sub_fetch_sequentially_consistent(&node->pending_deps, 1);
            release_cpu_node(node);
        }
    }

    halide_async_id_t out_id = make_timeline_id(node->out_slot, node->out_seq);
    clobber_async_ids(count, async_ids, out_id);

    int32_t rem = Synchronization::atomic_sub_fetch_sequentially_consistent(&node->pending_deps, 1);
    if (rem == 0) {
        dispatch_cpu_node(node);
    }
    release_cpu_node(node);
}

WEAK void free_host_ptr_cleanup(void *user_context, void *ctx) {
    if (ctx != nullptr) {
        halide_free(user_context, ctx);
    }
}

WEAK int halide_host_malloc_async(void *user_context, size_t size, void **out_ptr, uint32_t flags,
                                  int count, halide_async_id_t *async_ids) {
    if (out_ptr == nullptr || count < 0 || (count > 0 && async_ids == nullptr)) {
        return halide_error_code_generic_error;
    }

    if (size == 0) {
        *out_ptr = nullptr;
        return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    }

    constexpr int inline_deps = 16;
    halide_async_id_t stack_deps[inline_deps + 1];
    halide_async_id_t *unique_deps = (count <= inline_deps) ?
                                         stack_deps :
                                         (halide_async_id_t *)malloc(sizeof(halide_async_id_t) * size_t(count + 1));
    if (unique_deps == nullptr) {
        return halide_error_out_of_memory(user_context);
    }
    int dummy_unique = 0;
    int val_err = collect_unique_dependencies(count, async_ids, unique_deps, &dummy_unique);
    if (val_err != halide_error_code_success) {
        if (unique_deps != stack_deps) {
            free(unique_deps);
        }
        return val_err;
    }

    void *ptr = halide_malloc(user_context, size);
    if (ptr == nullptr) {
        if (unique_deps != stack_deps) {
            free(unique_deps);
        }
        return halide_error_out_of_memory(user_context);
    }
    *out_ptr = ptr;

    if ((flags & halide_async_malloc_zero_init) != 0) {
        AsyncCpuNode *node = nullptr;
        TimelineSlot *lane_slot = nullptr;
        int num_deps = 0;
        int err = submit_cpu_node(user_context, flags, count, async_ids,
                                  /*closure_bytes=*/0, &node, &lane_slot, unique_deps, &num_deps);
        if (err != halide_error_code_success) {
            if (unique_deps != stack_deps) {
                free(unique_deps);
            }
            halide_free(user_context, ptr);
            *out_ptr = nullptr;
            return err;
        }
        node->op = CpuAsyncOp::MemsetZero;
        node->memset_ptr = ptr;
        node->memset_bytes = size;
        size_t chunks = (size + parallel_memset_chunk_bytes - 1) / parallel_memset_chunk_bytes;
        node->total_tiles = chunks > 0x7FFFFFFFULL ? 0x7FFFFFFF : int(chunks);
        node->serial = (flags & halide_async_cpu_serial) != 0;
        launch_submitted_cpu_node(user_context, node, unique_deps, num_deps, count, async_ids);
        if (unique_deps != stack_deps) {
            free(unique_deps);
        }
        return halide_error_code_success;
    }

    if (unique_deps != stack_deps) {
        free(unique_deps);
    }
    return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
}

WEAK int halide_host_free_async(void *user_context, void *ptr, uint32_t /*flags*/,
                                int count, halide_async_id_t *async_ids) {
    return halide_defer_cleanup_async(user_context, count, async_ids,
                                      ptr != nullptr ? free_host_ptr_cleanup : nullptr, ptr);
}

WEAK int halide_host_buffer_malloc_async(void *user_context, halide_buffer_t *buf, uint32_t flags,
                                         int count, halide_async_id_t *async_ids) {
    int err = validate_buffer_async(user_context, buf, "halide_buffer_malloc_async");
    if (err != halide_error_code_success) {
        return err;
    }
    if (count < 0 || (count > 0 && async_ids == nullptr)) {
        return halide_error_code_generic_error;
    }
    if (buf->dimensions < 0) {
        return halide_error_code_bad_dimensions;
    }
    for (int d = 0; d < buf->dimensions; d++) {
        if (buf->dim[d].extent < 0) {
            return halide_error_code_buffer_extents_negative;
        }
    }
    if (buf->host != nullptr) {
        if ((flags & halide_async_malloc_zero_init) != 0) {
            size_t size = buf->size_in_bytes();
            if (size > 0) {
                constexpr int inline_deps = 16;
                halide_async_id_t stack_deps[inline_deps + 1];
                halide_async_id_t *unique_deps = (count <= inline_deps) ?
                                                     stack_deps :
                                                     (halide_async_id_t *)malloc(sizeof(halide_async_id_t) * size_t(count + 1));
                if (unique_deps == nullptr) {
                    return halide_error_out_of_memory(user_context);
                }
                AsyncCpuNode *node = nullptr;
                TimelineSlot *lane_slot = nullptr;
                int num_deps = 0;
                err = submit_cpu_node(user_context, flags, count, async_ids,
                                      /*closure_bytes=*/0, &node, &lane_slot, unique_deps, &num_deps);
                if (err != halide_error_code_success) {
                    if (unique_deps != stack_deps) {
                        free(unique_deps);
                    }
                    return err;
                }
                node->op = CpuAsyncOp::MemsetZero;
                node->memset_ptr = buf->begin();
                node->memset_bytes = size;
                size_t chunks = (size + parallel_memset_chunk_bytes - 1) / parallel_memset_chunk_bytes;
                node->total_tiles = chunks > 0x7FFFFFFFULL ? 0x7FFFFFFF : int(chunks);
                node->serial = (flags & halide_async_cpu_serial) != 0;
                launch_submitted_cpu_node(user_context, node, unique_deps, num_deps, count, async_ids);
                if (unique_deps != stack_deps) {
                    free(unique_deps);
                }
                return halide_error_code_success;
            }
        }
        return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    }

    size_t size = buf->size_in_bytes();
    ptrdiff_t neg_offset_bytes = buf->begin_offset() * ptrdiff_t(buf->type.bytes());
    void *raw_ptr = nullptr;
    err = halide_host_malloc_async(user_context, size > 0 ? size : 1, &raw_ptr, flags, count, async_ids);
    if (err != halide_error_code_success) {
        return err;
    }
    if (raw_ptr == nullptr) {
        return halide_error_code_out_of_memory;
    }
    buf->host = (uint8_t *)raw_ptr - neg_offset_bytes;
    buf->set_flag(halide_buffer_flag_is_crop, false);
    buf->set_flag(halide_buffer_flag_host_wrapped, false);
    return halide_error_code_success;
}

WEAK int halide_host_buffer_free_async(void *user_context, halide_buffer_t *buf, uint32_t /*flags*/,
                                       int count, halide_async_id_t *async_ids) {
    int err = validate_buffer_async(user_context, buf, "halide_buffer_free_async");
    if (err != halide_error_code_success) {
        return err;
    }

    if (buf->get_flag(halide_buffer_flag_is_crop) || buf->get_flag(halide_buffer_flag_host_wrapped)) {
        buf->host = nullptr;
        buf->set_flag(halide_buffer_flag_is_crop, false);
        buf->set_flag(halide_buffer_flag_host_wrapped, false);
        buf->set_host_dirty(false);
        return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    }

    void *raw_ptr = nullptr;
    if (buf->host != nullptr) {
        raw_ptr = buf->begin();
        buf->host = nullptr;
    }
    buf->set_host_dirty(false);
    return halide_defer_cleanup_async(user_context, count, async_ids,
                                      raw_ptr != nullptr ? free_host_ptr_cleanup : nullptr, raw_ptr);
}

WEAK int halide_host_buffer_copy_async(void *user_context, halide_buffer_t *src,
                                       const halide_async_interface_t * /*dst_async_interface*/,
                                       halide_buffer_t *dst, uint32_t flags,
                                       int count, halide_async_id_t *async_ids) {
    if (count < 0 || (count > 0 && async_ids == nullptr)) {
        return halide_error_code_generic_error;
    }
    if (src->host == nullptr || dst->host == nullptr) {
        return halide_error_code_host_is_null;
    }
    if (src->dimensions != dst->dimensions || src->type.bytes() != dst->type.bytes() ||
        dst->dimensions > MAX_COPY_DIMS) {
        return halide_error_code_device_buffer_copy_failed;
    }

    if (src == dst || (src->host == dst->host && src->size_in_bytes() == 0)) {
        return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    }

    device_copy c = make_buffer_copy(src, /*src_host=*/true, dst, /*dst_host=*/true);
    if (c.chunk_size == 0 || c.src == c.dst) {
        return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    }

    constexpr int inline_deps = 16;
    halide_async_id_t stack_deps[inline_deps + 1];
    halide_async_id_t *unique_deps = (count <= inline_deps) ?
                                         stack_deps :
                                         (halide_async_id_t *)malloc(sizeof(halide_async_id_t) * size_t(count + 1));
    if (unique_deps == nullptr) {
        return halide_error_out_of_memory(user_context);
    }

    uint32_t copy_flags = (flags & (halide_async_queue_compute | halide_async_queue_transfer)) ?
                              flags :
                              (flags | halide_async_queue_transfer);

    AsyncCpuNode *node = nullptr;
    TimelineSlot *lane_slot = nullptr;
    int num_deps = 0;
    int err = submit_cpu_node(user_context, copy_flags, count, async_ids,
                              /*closure_bytes=*/0, &node, &lane_slot, unique_deps, &num_deps);
    if (err != halide_error_code_success) {
        if (unique_deps != stack_deps) {
            free(unique_deps);
        }
        return err;
    }

    node->op = CpuAsyncOp::Copy;
    node->copy_desc = c;
    node->msan_dst_buf = nullptr;

    int top_dim = MAX_COPY_DIMS - 1;
    uint64_t total_bytes = c.chunk_size;
    for (uint64_t ext : c.extent) {
        total_bytes *= ext;
    }
    while (top_dim >= 0 && c.extent[top_dim] <= 1) {
        top_dim--;
    }

    const bool want_parallel_slices = !(flags & halide_async_cpu_serial) &&
                                      total_bytes >= parallel_memset_chunk_bytes &&
                                      top_dim >= 0 &&
                                      c.extent[top_dim] > 1 &&
                                      c.extent[top_dim] <= 0x7FFFFFFFULL;
    if (want_parallel_slices) {
        node->copy_outer_dim = top_dim;
        node->copy_outer_slice_count = c.extent[top_dim];
        node->total_tiles = int(c.extent[top_dim]);
        node->serial = false;
    } else {
        node->copy_outer_dim = -1;
        node->copy_outer_slice_count = 1;
        node->total_tiles = 1;
        node->serial = (flags & halide_async_cpu_serial) != 0;
    }

    launch_submitted_cpu_node(user_context, node, unique_deps, num_deps, count, async_ids);
    if (unique_deps != stack_deps) {
        free(unique_deps);
    }
    return halide_error_code_success;
}

WEAK int halide_host_buffer_crop_async(void *user_context, const halide_buffer_t *src,
                                       int slice_dim, int slice_pos, halide_buffer_t *dst,
                                       int count, halide_async_id_t *async_ids) {
    if (src->host == nullptr) {
        return halide_error_code_host_is_null;
    }
    if (dst->host != nullptr || dst->device != 0) {
        error(user_context) << "destination buffer already has an allocation in halide_buffer_crop_async";
        return halide_error_code_device_crop_failed;
    }

    int64_t byte_offset = 0;
    if (slice_dim < 0) {
        if (src->dimensions != dst->dimensions) {
            error(user_context) << "src and dst must have identical dimensionality for crop";
            return halide_error_code_device_crop_failed;
        }
        byte_offset = calc_device_crop_byte_offset(src, dst);
    } else {
        if (src->dimensions != dst->dimensions + 1 || slice_dim >= src->dimensions) {
            error(user_context) << "invalid slice_dim or dst dimensionality for slice";
            return halide_error_code_device_crop_failed;
        }
        if (slice_pos < src->dim[slice_dim].min ||
            slice_pos >= src->dim[slice_dim].min + src->dim[slice_dim].extent) {
            error(user_context) << "slice_pos out of bounds in halide_buffer_crop_async";
            return halide_error_code_device_crop_failed;
        }
        byte_offset = calc_device_slice_byte_offset(src, slice_dim, slice_pos);
        for (int src_d = 0, dst_d = 0; src_d < src->dimensions; src_d++) {
            if (src_d == slice_dim) {
                continue;
            }
            byte_offset += int64_t(dst->dim[dst_d].min - src->dim[src_d].min) *
                           int64_t(src->dim[src_d].stride) * int64_t(src->type.bytes());
            dst_d++;
        }
    }

    int err = halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    if (err != halide_error_code_success) {
        return err;
    }

    dst->host = src->host + byte_offset;
    dst->set_flag(halide_buffer_flag_is_crop, true);
    if (src->host_dirty()) {
        dst->set_host_dirty(true);
    }
    return halide_error_code_success;
}

WEAK int halide_host_buffer_wrap_native_async(void *user_context, halide_buffer_t *buf, uint64_t handle,
                                              int count, halide_async_id_t *async_ids) {
    if (buf->host != nullptr || buf->device != 0 || handle == 0) {
        return halide_error_code_device_wrap_native_failed;
    }
    int err = halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    if (err != halide_error_code_success) {
        return err;
    }
    buf->host = (uint8_t *)(uintptr_t)handle;
    buf->set_flag(halide_buffer_flag_host_wrapped, true);
    return halide_error_code_success;
}

WEAK int halide_host_buffer_detach_native_async(void *user_context, halide_buffer_t *buf,
                                                int count, halide_async_id_t *async_ids) {
    int err = halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    if (err != halide_error_code_success) {
        return err;
    }
    if (buf->get_flag(halide_buffer_flag_host_wrapped)) {
        buf->host = nullptr;
        buf->set_flag(halide_buffer_flag_host_wrapped, false);
    }
    return halide_error_code_success;
}

WEAK int halide_host_initialize_kernels_async(void *user_context, void **state_ptr, const char *src, int /*size*/,
                                              int count, halide_async_id_t *async_ids) {
    if (state_ptr == nullptr) {
        return halide_error_code_generic_error;
    }
    int err = halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    if (err != halide_error_code_success) {
        return err;
    }
    if (*state_ptr == nullptr && src != nullptr) {
        *state_ptr = const_cast<char *>(src);
    }
    return halide_error_code_success;
}

WEAK int halide_host_finalize_kernels_async(void *user_context, void * /*state_ptr*/,
                                            int count, halide_async_id_t *async_ids) {
    return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
}

WEAK int halide_host_run_async(void *user_context, void *state_ptr, const char * /*entry_name*/,
                               int blocksX, int blocksY, int blocksZ,
                               int /*threadsX*/, int /*threadsY*/, int /*threadsZ*/,
                               int /*shared_mem_bytes*/, const halide_type_t arg_types[],
                               void *args[], const int8_t arg_is_buffer[], uint32_t flags,
                               int count, halide_async_id_t *async_ids) {
    if (count < 0 || (count > 0 && async_ids == nullptr)) {
        return halide_error_code_generic_error;
    }
    if (state_ptr == nullptr || blocksX < 0 || blocksY < 0 || blocksZ < 0) {
        return halide_error_code_device_run_failed;
    }
    if (blocksX == 0 || blocksY == 0 || blocksZ == 0) {
        return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    }

    uint64_t total_tiles_64 = uint64_t(blocksX) * uint64_t(blocksY) * uint64_t(blocksZ);
    if (total_tiles_64 > 0x7FFFFFFFULL) {
        return halide_error_code_device_run_failed;
    }

    uint32_t num_args = 0;
    size_t packed_args_bytes = 0;
    size_t buf_snapshots_bytes = 0;
    const bool single_struct_closure =
        (args != nullptr && args[0] != nullptr && args[1] == nullptr &&
         (arg_is_buffer == nullptr || arg_is_buffer[0] == 0) &&
         arg_types != nullptr && arg_types[0].code == halide_type_struct);

    if (single_struct_closure) {
        num_args = 1;
        packed_args_bytes = size_t(arg_types[0].bytes());
    } else if (args != nullptr) {
        while (args[num_args] != nullptr) {
            const bool is_buf = (arg_is_buffer != nullptr && arg_is_buffer[num_args] != 0);
            if (is_buf) {
                const halide_buffer_t *b = (const halide_buffer_t *)args[num_args];
                if (b->dimensions < 0) {
                    return halide_error_code_bad_dimensions;
                }
                packed_args_bytes = align_up(packed_args_bytes, sizeof(void *)) + sizeof(void *);
                buf_snapshots_bytes = align_up(buf_snapshots_bytes, alignof(halide_buffer_t)) +
                                      sizeof(halide_buffer_t) +
                                      size_t(b->dimensions) * sizeof(halide_dimension_t);
            } else {
                if (arg_types == nullptr) {
                    return halide_error_code_device_run_failed;
                }
                size_t sz = size_t(arg_types[num_args].bytes());
                size_t align = (sz >= 8) ? 8 : (sz >= 4 ? 4 : (sz >= 2 ? 2 : 1));
                packed_args_bytes = align_up(packed_args_bytes, align) + sz;
            }
            num_args++;
        }
    }

    size_t snapshots_rel_offset = align_up(packed_args_bytes, alignof(halide_buffer_t));
    size_t total_closure_bytes = snapshots_rel_offset + buf_snapshots_bytes;

    constexpr int inline_deps = 16;
    halide_async_id_t stack_deps[inline_deps + 1];
    halide_async_id_t *unique_deps = (count <= inline_deps) ?
                                         stack_deps :
                                         (halide_async_id_t *)malloc(sizeof(halide_async_id_t) * size_t(count + 1));
    if (unique_deps == nullptr) {
        return halide_error_out_of_memory(user_context);
    }

    AsyncCpuNode *node = nullptr;
    TimelineSlot *lane_slot = nullptr;
    int num_deps = 0;
    int err = submit_cpu_node(user_context, flags, count, async_ids,
                              total_closure_bytes, &node, &lane_slot, unique_deps, &num_deps);
    if (err != halide_error_code_success) {
        if (unique_deps != stack_deps) {
            free(unique_deps);
        }
        return err;
    }

    node->op = CpuAsyncOp::Run;
    node->task_fn = (halide_task_t)state_ptr;
    node->total_tiles = int(total_tiles_64);
    node->serial = (flags & halide_async_cpu_serial) != 0;

    if (total_closure_bytes > 0) {
        uint8_t *closure_base = node->closure_ptr();
        if (single_struct_closure) {
            memcpy(closure_base, args[0], packed_args_bytes);
        } else {
            size_t arg_off = 0;
            size_t snap_off = snapshots_rel_offset;
            for (uint32_t i = 0; i < num_args; i++) {
                const bool is_buf = (arg_is_buffer != nullptr && arg_is_buffer[i] != 0);
                if (is_buf) {
                    const halide_buffer_t *src_b = (const halide_buffer_t *)args[i];
                    snap_off = align_up(snap_off, alignof(halide_buffer_t));
                    halide_buffer_t *dst_b = (halide_buffer_t *)(closure_base + snap_off);
                    halide_dimension_t *dst_dims = (halide_dimension_t *)(dst_b + 1);
                    *dst_b = *src_b;
                    dst_b->dim = src_b->dimensions > 0 ? dst_dims : nullptr;
                    for (int d = 0; d < src_b->dimensions; d++) {
                        dst_dims[d] = src_b->dim[d];
                    }
                    snap_off += sizeof(halide_buffer_t) + size_t(src_b->dimensions) * sizeof(halide_dimension_t);

                    arg_off = align_up(arg_off, sizeof(void *));
                    memcpy(closure_base + arg_off, &dst_b, sizeof(void *));
                    arg_off += sizeof(void *);
                } else {
                    size_t sz = size_t(arg_types[i].bytes());
                    size_t align = (sz >= 8) ? 8 : (sz >= 4 ? 4 : (sz >= 2 ? 2 : 1));
                    arg_off = align_up(arg_off, align);
                    if (sz > 0) {
                        memcpy(closure_base + arg_off, args[i], sz);
                    }
                    arg_off += sz;
                }
            }
        }
    }

    launch_submitted_cpu_node(user_context, node, unique_deps, num_deps, count, async_ids);
    if (unique_deps != stack_deps) {
        free(unique_deps);
    }
    return halide_error_code_success;
}

WEAK int halide_host_fence_async(void *user_context, uint32_t flags,
                                 int count, halide_async_id_t *async_ids) {
    if (count < 0 || (count > 0 && async_ids == nullptr)) {
        return halide_error_code_generic_error;
    }
    constexpr int inline_deps = 16;
    halide_async_id_t stack_deps[inline_deps + 1];
    halide_async_id_t *unique_deps = (count <= inline_deps) ?
                                         stack_deps :
                                         (halide_async_id_t *)malloc(sizeof(halide_async_id_t) * size_t(count + 1));
    if (unique_deps == nullptr) {
        return halide_error_out_of_memory(user_context);
    }

    AsyncCpuNode *node = nullptr;
    TimelineSlot *lane_slot = nullptr;
    int num_deps = 0;
    int err = submit_cpu_node(user_context, flags, count, async_ids,
                              /*closure_bytes=*/0, &node, &lane_slot, unique_deps, &num_deps);
    if (err != halide_error_code_success) {
        if (unique_deps != stack_deps) {
            free(unique_deps);
        }
        return err;
    }

    node->op = CpuAsyncOp::Fence;
    node->total_tiles = 0;
    launch_submitted_cpu_node(user_context, node, unique_deps, num_deps, count, async_ids);
    if (unique_deps != stack_deps) {
        free(unique_deps);
    }
    return halide_error_code_success;
}

WEAK int halide_host_release_async(void *user_context, int count, halide_async_id_t *async_ids) {
    return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
}

WEAK halide_async_interface_impl_t host_async_interface_impl = {
    halide_use_jit_module,
    halide_release_jit_module,
    nullptr,  // device_interface (host buffers have device_interface == nullptr)
    halide_host_malloc_async,
    halide_host_free_async,
    halide_host_buffer_malloc_async,
    halide_host_buffer_free_async,
    halide_host_buffer_copy_async,
    halide_host_buffer_crop_async,
    halide_host_buffer_wrap_native_async,
    halide_host_buffer_detach_native_async,
    halide_host_initialize_kernels_async,
    halide_host_finalize_kernels_async,
    halide_host_run_async,
    halide_host_fence_async,
    halide_host_release_async,
};

WEAK halide_async_interface_t host_async_interface = {
    halide_malloc_async,
    halide_free_async,
    halide_buffer_malloc_async,
    halide_buffer_free_async,
    halide_buffer_copy_async,
    halide_buffer_crop_async,
    halide_buffer_wrap_native_async,
    halide_buffer_detach_native_async,
    halide_initialize_kernels_async,
    halide_finalize_kernels_async,
    halide_run_async,
    halide_fence_async,
    halide_release_async,
    &host_async_interface_impl,
};

}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

using namespace Halide::Runtime::Internal;

extern "C" {

WEAK const struct halide_async_interface_t *halide_host_interface_async(void) {
    return &host_async_interface;
}

WEAK int halide_default_buffer_crop_async(void *user_context,
                                          const struct halide_buffer_t * /*src*/,
                                          int /*slice_dim*/, int /*slice_pos*/,
                                          struct halide_buffer_t * /*dst*/,
                                          int /*count*/, halide_async_id_t * /*async_ids*/) {
    error(user_context) << "async_interface does not support cropping or slicing";
    return halide_error_code_device_crop_unsupported;
}

WEAK int halide_default_buffer_wrap_native_async(void *user_context,
                                                 struct halide_buffer_t *buf, uint64_t handle,
                                                 int count, halide_async_id_t *async_ids) {
    if (buf->device != 0 || buf->device_interface == nullptr) {
        return halide_error_code_device_wrap_native_failed;
    }
    int err = halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    if (err != halide_error_code_success) {
        return err;
    }
    buf->device_interface->impl->use_module();
    buf->device = handle;
    return halide_error_code_success;
}

WEAK int halide_default_buffer_detach_native_async(void *user_context,
                                                   struct halide_buffer_t *buf,
                                                   int count, halide_async_id_t *async_ids) {
    int err = validate_buffer_async(user_context, buf, "halide_default_buffer_detach_native_async");
    if (err != halide_error_code_success) {
        return err;
    }
    err = halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    if (err != halide_error_code_success) {
        return err;
    }
    if (buf->device == 0) {
        return halide_error_code_success;
    }
    buf->device_interface->impl->release_module();
    buf->device = 0;
    buf->device_interface = nullptr;
    return halide_error_code_success;
}

WEAK int halide_malloc_async(void *user_context, size_t size, void **out_ptr,
                             const struct halide_async_interface_t *async_interface,
                             uint32_t flags, int count, halide_async_id_t *async_ids) {
    if (async_interface == nullptr) {
        async_interface = halide_host_interface_async();
    }
    if (async_interface->impl == nullptr || async_interface->impl->malloc_async == nullptr) {
        return halide_error_no_device_interface(user_context);
    }
    UseAsyncModule use_mod(async_interface);
    return async_interface->impl->malloc_async(user_context, size, out_ptr, flags, count, async_ids);
}

WEAK int halide_free_async(void *user_context, void *ptr,
                           const struct halide_async_interface_t *async_interface,
                           uint32_t flags, int count, halide_async_id_t *async_ids) {
    if (async_interface == nullptr) {
        async_interface = halide_host_interface_async();
    }
    if (async_interface->impl == nullptr || async_interface->impl->free_async == nullptr) {
        return halide_error_no_device_interface(user_context);
    }
    UseAsyncModule use_mod(async_interface);
    return async_interface->impl->free_async(user_context, ptr, flags, count, async_ids);
}

WEAK int halide_buffer_malloc_async(void *user_context, struct halide_buffer_t *buf,
                                    const struct halide_async_interface_t *async_interface,
                                    uint32_t flags, int count, halide_async_id_t *async_ids) {
    int err = validate_buffer_async(user_context, buf, "halide_buffer_malloc_async");
    if (err != halide_error_code_success) {
        return err;
    }
    if (async_interface == nullptr) {
        async_interface = halide_host_interface_async();
    }
    if (async_interface->impl == nullptr || async_interface->impl->buffer_malloc_async == nullptr) {
        return halide_error_no_device_interface(user_context);
    }
    if (buf->device_interface != nullptr && async_interface->impl->device_interface != nullptr &&
        buf->device_interface != async_interface->impl->device_interface) {
        halide_error(user_context, "halide_buffer_malloc_async does not support switching device interfaces\n");
        return halide_error_code_incompatible_device_interface;
    }
    UseAsyncModule use_mod(async_interface);
    return async_interface->impl->buffer_malloc_async(user_context, buf, flags, count, async_ids);
}

WEAK int halide_buffer_free_async(void *user_context, struct halide_buffer_t *buf,
                                  uint32_t flags, int count, halide_async_id_t *async_ids) {
    int err = validate_buffer_async(user_context, buf, "halide_buffer_free_async");
    if (err != halide_error_code_success) {
        return err;
    }
    const halide_async_interface_t *async_interface = resolve_buffer_interface_async(buf);
    if (buf->device != 0 && async_interface == halide_host_interface_async()) {
        return halide_error_code_incompatible_device_interface;
    }
    if (async_interface->impl == nullptr || async_interface->impl->buffer_free_async == nullptr) {
        return halide_error_code_device_free_failed;
    }
    UseAsyncModule use_mod(async_interface);
    err = async_interface->impl->buffer_free_async(user_context, buf, flags, count, async_ids);
    if (err != halide_error_code_success) {
        return err;
    }
    if (async_interface != halide_host_interface_async() &&
        (buf->host != nullptr || buf->get_flag(halide_buffer_flag_is_crop) ||
         buf->get_flag(halide_buffer_flag_host_wrapped)) &&
        (flags & halide_async_malloc_host_visible) != 0) {
        return halide_host_buffer_free_async(user_context, buf, flags, count, async_ids);
    }
    return halide_error_code_success;
}

WEAK int halide_buffer_copy_async(void *user_context, struct halide_buffer_t *src,
                                  const struct halide_async_interface_t *dst_async_interface,
                                  struct halide_buffer_t *dst,
                                  uint32_t flags, int count, halide_async_id_t *async_ids) {
    int err = validate_buffer_async(user_context, src, "halide_buffer_copy_async");
    if (err != halide_error_code_success) {
        return err;
    }
    err = validate_buffer_async(user_context, dst, "halide_buffer_copy_async");
    if (err != halide_error_code_success) {
        return err;
    }

    const halide_async_interface_t *host_interface = halide_host_interface_async();
    if (dst_async_interface == nullptr) {
        dst_async_interface = host_interface;
    }
    if (dst_async_interface->impl == nullptr || dst_async_interface->impl->buffer_copy_async == nullptr) {
        return halide_error_no_device_interface(user_context);
    }

    const halide_async_interface_t *src_async_interface = resolve_buffer_interface_async(src);
    if (src_async_interface->impl == nullptr || src_async_interface->impl->buffer_copy_async == nullptr) {
        return halide_error_code_device_buffer_copy_failed;
    }
    UseAsyncModule use_src(src_async_interface);
    UseAsyncModule use_dst(dst_async_interface);

    const bool to_host = (dst_async_interface == host_interface);
    const bool to_device = !to_host;

    if (to_device && dst->device_interface != nullptr &&
        dst_async_interface->impl->device_interface != nullptr &&
        dst->device_interface != dst_async_interface->impl->device_interface) {
        halide_error(user_context, "halide_buffer_copy_async does not support switching device interfaces\n");
        return halide_error_code_incompatible_device_interface;
    }

    if (to_device && dst->device == 0) {
        if (dst_async_interface->impl->buffer_malloc_async == nullptr) {
            return halide_error_code_device_malloc_failed;
        }
        err = dst_async_interface->impl->buffer_malloc_async(user_context, dst,
                                                             flags & halide_async_malloc_host_visible,
                                                             count, async_ids);
        if (err != halide_error_code_success) {
            return err;
        }
    }

    const bool from_device_valid = (src->device != 0) && (src->host == nullptr || !src->host_dirty());
    const bool from_host_valid = (src->host != nullptr) && (!src->device_dirty() || src_async_interface == host_interface);

    if (to_host && dst->host == nullptr) {
        return halide_error_code_host_is_null;
    }

    if (src == dst) {
        if (to_host) {
            if (!src->device_dirty()) {
                return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
            }
            err = src_async_interface->impl->buffer_copy_async(user_context, src, host_interface, dst, flags, count, async_ids);
            if (err == halide_error_code_success) {
                dst->set_device_dirty(false);
            }
            return err;
        } else {
            if (!src->host_dirty()) {
                return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
            }
            err = dst_async_interface->impl->buffer_copy_async(user_context, src, dst_async_interface, dst, flags, count, async_ids);
            if (err == halide_error_code_success) {
                dst->set_host_dirty(false);
            }
            return err;
        }
    }

    int result = halide_error_code_incompatible_device_interface;
    if (from_device_valid && to_device) {
        result = dst_async_interface->impl->buffer_copy_async(user_context, src, dst_async_interface, dst, flags, count, async_ids);
    }

    if (result == halide_error_code_incompatible_device_interface) {
        if (to_host && from_host_valid) {
            result = host_interface->impl->buffer_copy_async(user_context, src, host_interface, dst, flags, count, async_ids);
        } else if (to_host && from_device_valid) {
            result = src_async_interface->impl->buffer_copy_async(user_context, src, host_interface, dst, flags, count, async_ids);
        } else if (to_device && from_host_valid) {
            result = dst_async_interface->impl->buffer_copy_async(user_context, src, dst_async_interface, dst, flags, count, async_ids);
        } else if (to_device && from_device_valid) {
            if (dst->host != nullptr) {
                result = src_async_interface->impl->buffer_copy_async(user_context, src, host_interface, dst, flags, count, async_ids);
                if (result == halide_error_code_success) {
                    dst->set_host_dirty(true);
                    result = dst_async_interface->impl->buffer_copy_async(user_context, dst, dst_async_interface, dst, flags, count, async_ids);
                }
            } else if (src->host != nullptr) {
                result = src_async_interface->impl->buffer_copy_async(user_context, src, host_interface, src, flags, count, async_ids);
                if (result == halide_error_code_success) {
                    src->set_device_dirty(false);
                    result = dst_async_interface->impl->buffer_copy_async(user_context, src, dst_async_interface, dst, flags, count, async_ids);
                }
            }
        }
    }

    if (result == halide_error_code_success) {
        if (to_device) {
            dst->set_host_dirty(false);
            dst->set_device_dirty(true);
        } else {
            dst->set_host_dirty(true);
            dst->set_device_dirty(false);
        }
    }
    return result;
}

WEAK int halide_buffer_crop_async(void *user_context, const struct halide_buffer_t *src,
                                  int slice_dim, int slice_pos, struct halide_buffer_t *dst,
                                  int count, halide_async_id_t *async_ids) {
    int err = validate_buffer_async(user_context, src, "halide_buffer_crop_async");
    if (err != halide_error_code_success) {
        return err;
    }
    err = validate_buffer_async(user_context, dst, "halide_buffer_crop_async");
    if (err != halide_error_code_success) {
        return err;
    }

    const halide_async_interface_t *src_async_interface = resolve_buffer_interface_async(src);
    if ((src->device != 0 && src_async_interface == halide_host_interface_async()) ||
        src_async_interface->impl == nullptr ||
        src_async_interface->impl->buffer_crop_async == nullptr) {
        return halide_error_code_device_crop_unsupported;
    }
    UseAsyncModule use_mod(src_async_interface);
    return src_async_interface->impl->buffer_crop_async(user_context, src, slice_dim, slice_pos, dst, count, async_ids);
}

WEAK int halide_buffer_wrap_native_async(void *user_context, struct halide_buffer_t *buf, uint64_t handle,
                                         const struct halide_async_interface_t *async_interface,
                                         int count, halide_async_id_t *async_ids) {
    int err = validate_buffer_async(user_context, buf, "halide_buffer_wrap_native_async");
    if (err != halide_error_code_success) {
        return err;
    }
    if (async_interface == nullptr) {
        async_interface = halide_host_interface_async();
    }
    if (async_interface->impl == nullptr || async_interface->impl->buffer_wrap_native_async == nullptr) {
        return halide_error_no_device_interface(user_context);
    }
    if (buf->device_interface != nullptr && async_interface->impl->device_interface != nullptr &&
        buf->device_interface != async_interface->impl->device_interface) {
        error(user_context) << "halide_buffer_wrap_native_async doesn't support switching interfaces";
        return halide_error_code_incompatible_device_interface;
    }
    if (async_interface->impl->device_interface != nullptr) {
        buf->device_interface = async_interface->impl->device_interface;
    }
    UseAsyncModule use_mod(async_interface);
    return async_interface->impl->buffer_wrap_native_async(user_context, buf, handle, count, async_ids);
}

WEAK int halide_buffer_detach_native_async(void *user_context, struct halide_buffer_t *buf,
                                           int count, halide_async_id_t *async_ids) {
    int err = validate_buffer_async(user_context, buf, "halide_buffer_detach_native_async");
    if (err != halide_error_code_success) {
        return err;
    }
    const halide_async_interface_t *async_interface = resolve_buffer_interface_async(buf);
    if (async_interface->impl == nullptr || async_interface->impl->buffer_detach_native_async == nullptr) {
        return halide_error_code_device_detach_native_failed;
    }
    UseAsyncModule use_mod(async_interface);
    return async_interface->impl->buffer_detach_native_async(user_context, buf, count, async_ids);
}

WEAK int halide_initialize_kernels_async(void *user_context, void **state_ptr, const char *src, int size,
                                         const struct halide_async_interface_t *async_interface,
                                         int count, halide_async_id_t *async_ids) {
    if (async_interface == nullptr) {
        async_interface = halide_host_interface_async();
    }
    if (async_interface->impl == nullptr || async_interface->impl->initialize_kernels_async == nullptr) {
        return halide_error_no_device_interface(user_context);
    }
    UseAsyncModule use_mod(async_interface);
    return async_interface->impl->initialize_kernels_async(user_context, state_ptr, src, size, count, async_ids);
}

WEAK int halide_finalize_kernels_async(void *user_context, void *state_ptr,
                                       const struct halide_async_interface_t *async_interface,
                                       int count, halide_async_id_t *async_ids) {
    if (async_interface == nullptr) {
        async_interface = halide_host_interface_async();
    }
    if (async_interface->impl == nullptr || async_interface->impl->finalize_kernels_async == nullptr) {
        return halide_error_no_device_interface(user_context);
    }
    UseAsyncModule use_mod(async_interface);
    return async_interface->impl->finalize_kernels_async(user_context, state_ptr, count, async_ids);
}

WEAK int halide_run_async(void *user_context, void *state_ptr, const char *entry_name,
                          int blocksX, int blocksY, int blocksZ,
                          int threadsX, int threadsY, int threadsZ,
                          int shared_mem_bytes, const struct halide_type_t arg_types[],
                          void *args[], const int8_t arg_is_buffer[],
                          const struct halide_async_interface_t *async_interface,
                          uint32_t flags, int count, halide_async_id_t *async_ids) {
    if (async_interface == nullptr) {
        async_interface = halide_host_interface_async();
    }
    if (async_interface->impl == nullptr || async_interface->impl->run_async == nullptr) {
        return halide_error_no_device_interface(user_context);
    }
    UseAsyncModule use_mod(async_interface);
    return async_interface->impl->run_async(user_context, state_ptr, entry_name,
                                            blocksX, blocksY, blocksZ,
                                            threadsX, threadsY, threadsZ,
                                            shared_mem_bytes, arg_types, args, arg_is_buffer,
                                            flags, count, async_ids);
}

WEAK int halide_fence_async(void *user_context, const struct halide_async_interface_t *async_interface,
                            uint32_t flags, int count, halide_async_id_t *async_ids) {
    if (count < 0 || (count > 0 && async_ids == nullptr)) {
        return halide_error_code_generic_error;
    }

    if ((flags & halide_async_flag_manual_signal) != 0) {
        for (int i = 0; i < count; i++) {
            if (async_ids[i] != halide_async_id_ready) {
                bool done = false;
                int q_err = timeline_query_id(user_context, async_ids[i], &done);
                if (q_err == halide_error_code_invalid_async_id) {
                    return q_err;
                }
            }
        }
        TimelineSlot *vslot = nullptr;
        int err = allocate_timeline_slot(user_context, nullptr, nullptr, nullptr,
                                         /*is_virtual_pool_slot=*/true, &vslot);
        if (err != halide_error_code_success) {
            return err;
        }
        uint64_t out_seq = 0;
        {
            ScopedMutexLock guard(&vslot->lock);
            out_seq = vslot->next_seq + 1;
            store_u64_release_locked(&vslot->next_seq, out_seq);
        }
        clobber_async_ids(count, async_ids, make_timeline_id(vslot->slot_index, out_seq));
        return halide_error_code_success;
    }

    if (async_interface == nullptr) {
        return halide_defer_cleanup_async(user_context, count, async_ids, nullptr, nullptr);
    }
    if (async_interface->impl == nullptr || async_interface->impl->fence_async == nullptr) {
        return halide_error_no_device_interface(user_context);
    }
    UseAsyncModule use_mod(async_interface);
    return async_interface->impl->fence_async(user_context, flags, count, async_ids);
}

WEAK int halide_release_async(void *user_context, const struct halide_async_interface_t *async_interface,
                              int count, halide_async_id_t *async_ids) {
    if (async_interface == nullptr) {
        async_interface = halide_host_interface_async();
    }
    if (async_interface->impl == nullptr || async_interface->impl->release_async == nullptr) {
        return halide_error_no_device_interface(user_context);
    }
    UseAsyncModule use_mod(async_interface);
    return async_interface->impl->release_async(user_context, count, async_ids);
}

WEAK int halide_signal_async(void *user_context, int count, halide_async_id_t *async_ids) {
    if (count < 0 || (count > 0 && async_ids == nullptr)) {
        return halide_error_code_generic_error;
    }
    for (int i = 0; i < count; i++) {
        halide_async_id_t id = async_ids[i];
        if (id == halide_async_id_ready) {
            continue;
        }
        TimelineSlot *slot = get_timeline_slot(timeline_slot_index(id));
        uint64_t seq = timeline_seq(id);
        if (slot == nullptr || seq == 0 || seq > load_u64_acquire(slot, &slot->next_seq)) {
            return halide_error_code_invalid_async_id;
        }
    }
    for (int i = 0; i < count; i++) {
        halide_async_id_t id = async_ids[i];
        if (id != halide_async_id_ready) {
            timeline_complete_seq(user_context, timeline_slot_index(id), timeline_seq(id),
                                  halide_error_code_success);
            async_ids[i] = halide_async_id_ready;
        }
    }
    return halide_error_code_success;
}

WEAK int halide_query_async(void *user_context, halide_async_id_t async_id, bool *out_done) {
    return timeline_query_id(user_context, async_id, out_done);
}

WEAK int halide_wait_async(void *user_context, int count, halide_async_id_t *async_ids,
                           uint32_t flags, uint64_t timeout_ns) {
    return timeline_wait_ids(user_context, count, async_ids, flags, timeout_ns);
}

}  // extern "C"
