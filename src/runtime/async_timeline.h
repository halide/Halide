#ifndef HALIDE_RUNTIME_ASYNC_TIMELINE_H
#define HALIDE_RUNTIME_ASYNC_TIMELINE_H

#include "HalideRuntime.h"
#include "cpu_work_async.h"
#include "printer.h"
#include "runtime_atomics.h"
#include "scoped_mutex_lock.h"

extern "C" {
extern void *malloc(size_t);
extern void free(void *);
}

namespace Halide {
namespace Runtime {
namespace Internal {

constexpr uint32_t timeline_seq_bits = 48;
constexpr uint64_t timeline_seq_mask = (uint64_t(1) << timeline_seq_bits) - 1;
constexpr uint32_t timeline_slab_size = 256;
constexpr uint32_t timeline_max_slabs = 256;  // Up to 65535 slots (slot 0 reserved)

ALWAYS_INLINE halide_async_id_t make_timeline_id(uint16_t slot, uint64_t seq) {
    return (uint64_t(slot) << timeline_seq_bits) | (seq & timeline_seq_mask);
}

ALWAYS_INLINE uint16_t timeline_slot_index(halide_async_id_t id) {
    return uint16_t(id >> timeline_seq_bits);
}

ALWAYS_INLINE uint64_t timeline_seq(halide_async_id_t id) {
    return id & timeline_seq_mask;
}

typedef void (*AsyncContinuationFn)(void *user_context, void *ctx, int error_code);

// 32-bit runtime modules are compiled for a generic i386 triple, where 64-bit
// members are only 4-byte aligned, but are then linked with the target's data
// layout, which may align them to 8 bytes (e.g. Windows x86, ARM). Every 64-bit
// member (and every struct containing one) in these structs is explicitly
// 8-byte aligned so that clang's offsets and sizes agree with both layouts.

struct AsyncContinuation {
    alignas(8) uint64_t target_seq;
    AsyncContinuationFn fn;
    void *user_context;
    void *ctx;
    AsyncContinuation *next;
};

/** Optional hooks implemented by GPU/device backends to integrate native
 * hardware timeline primitives (VkSemaphore, CUstream/CUevent, MTLSharedEvent,
 * ID3D12Fence, cl_event, WGPUQueue) into the shared timeline registry.
 * CPU timelines leave `ops == nullptr`.
 */
struct AsyncTimelineBackendOps {
    int (*poll_completed)(void *user_context, void *backend_ctx, uint64_t *out_seq);
    int (*wait_until)(void *user_context, void *backend_ctx, uint64_t target_seq, uint64_t timeout_ns);
    int (*arm_notify)(void *user_context, uint16_t slot_index, void *backend_ctx, uint64_t target_seq);
};

constexpr uint32_t timeline_error_ring_size = 64;

struct TimelineErrorEntry {
    alignas(8) uint64_t seq;
    int32_t code;
};

struct TimelineSlot {
    halide_mutex lock;
    alignas(8) uint64_t next_seq;
    alignas(8) uint64_t completed_seq;
    alignas(8) uint64_t bridged_seq;
    alignas(8) halide_async_id_t last_submitted_id;
    int32_t has_errors;
    uint32_t error_count;
    TimelineErrorEntry errors[timeline_error_ring_size];
    uint16_t slot_index;
    uint16_t next_free_virtual;
    bool is_virtual_pool_slot;
    bool in_virtual_free_list;
    const halide_async_interface_t *owner_iface;
    void *backend_ctx;
    const AsyncTimelineBackendOps *ops;
    AsyncContinuation *continuations;
};

struct TimelineRegistry {
    halide_mutex mutex;
    uint32_t slots_allocated;
    uint16_t virtual_free_head;
    TimelineSlot *slabs[timeline_max_slabs];
};

WEAK TimelineRegistry timeline_registry = {};

ALWAYS_INLINE uint64_t load_u64_acquire(TimelineSlot *slot, uint64_t *field) {
#ifdef BITS_64
    uint64_t val;
    Synchronization::atomic_load_acquire(field, &val);
    return val;
#else
    ScopedMutexLock guard(&slot->lock);
    return *field;
#endif
}

ALWAYS_INLINE void store_u64_release_locked(uint64_t *field, uint64_t val) {
#ifdef BITS_64
    Synchronization::atomic_store_release(field, &val);
#else
    *field = val;
#endif
}

WEAK TimelineSlot *get_timeline_slot(uint16_t slot_index) {
    if (slot_index == 0) {
        return nullptr;
    }
    uint32_t allocated = 0;
    Synchronization::atomic_load_acquire(&timeline_registry.slots_allocated, &allocated);
    if (uint32_t(slot_index) > allocated) {
        return nullptr;
    }
    uint32_t slab_idx = uint32_t(slot_index) / timeline_slab_size;
    uint32_t offset = uint32_t(slot_index) % timeline_slab_size;
    TimelineSlot *slab = nullptr;
    Synchronization::atomic_load_acquire(&timeline_registry.slabs[slab_idx], &slab);
    if (slab == nullptr) {
        return nullptr;
    }
    return &slab[offset];
}

WEAK int allocate_timeline_slot(void *user_context,
                                const halide_async_interface_t *owner_iface,
                                void *backend_ctx,
                                const AsyncTimelineBackendOps *ops,
                                bool is_virtual_pool_slot,
                                TimelineSlot **out_slot) {
    ScopedMutexLock guard(&timeline_registry.mutex);

    if (is_virtual_pool_slot && timeline_registry.virtual_free_head != 0) {
        uint16_t idx = timeline_registry.virtual_free_head;
        TimelineSlot *slot = &timeline_registry.slabs[idx / timeline_slab_size][idx % timeline_slab_size];
        timeline_registry.virtual_free_head = slot->next_free_virtual;
        slot->next_free_virtual = 0;
        slot->in_virtual_free_list = false;
        *out_slot = slot;
        return halide_error_code_success;
    }

    uint32_t next_idx = timeline_registry.slots_allocated + 1;
    if (next_idx >= timeline_slab_size * timeline_max_slabs) {
        halide_error(user_context, "Async timeline registry exhausted maximum 65535 timeline slots.\n");
        return halide_error_code_out_of_memory;
    }

    uint32_t slab_idx = next_idx / timeline_slab_size;
    uint32_t offset = next_idx % timeline_slab_size;
    TimelineSlot *slab = timeline_registry.slabs[slab_idx];
    if (slab == nullptr) {
        slab = (TimelineSlot *)malloc(sizeof(TimelineSlot) * timeline_slab_size);
        if (slab == nullptr) {
            return halide_error_out_of_memory(user_context);
        }
        memset(slab, 0, sizeof(TimelineSlot) * timeline_slab_size);
        Synchronization::atomic_store_release(&timeline_registry.slabs[slab_idx], &slab);
    }

    TimelineSlot *slot = &slab[offset];
    slot->slot_index = uint16_t(next_idx);
    slot->is_virtual_pool_slot = is_virtual_pool_slot;
    slot->owner_iface = owner_iface;
    slot->backend_ctx = backend_ctx;
    slot->ops = ops;

    Synchronization::atomic_store_release(&timeline_registry.slots_allocated, &next_idx);
    *out_slot = slot;
    return halide_error_code_success;
}

/** Resolve an async ticket's owning interface, backend context, and sequence.
 * Enables O(1) native hardware queue waits when `out_iface == my_iface`.
 */
WEAK int timeline_resolve(halide_async_id_t id,
                          const halide_async_interface_t **out_iface,
                          void **out_backend_ctx,
                          uint64_t *out_seq) {
    if (id == halide_async_id_ready) {
        if (out_iface != nullptr) {
            *out_iface = nullptr;
        }
        if (out_backend_ctx != nullptr) {
            *out_backend_ctx = nullptr;
        }
        if (out_seq != nullptr) {
            *out_seq = 0;
        }
        return halide_error_code_success;
    }
    uint16_t slot_idx = timeline_slot_index(id);
    uint64_t seq = timeline_seq(id);
    TimelineSlot *slot = get_timeline_slot(slot_idx);
    if (slot == nullptr || seq == 0) {
        return halide_error_code_invalid_async_id;
    }
    if (out_iface != nullptr) {
        *out_iface = slot->owner_iface;
    }
    if (out_backend_ctx != nullptr) {
        *out_backend_ctx = slot->backend_ctx;
    }
    if (out_seq != nullptr) {
        *out_seq = seq;
    }
    return halide_error_code_success;
}

WEAK void timeline_complete_seq(void *user_context, uint16_t slot_index, uint64_t seq, int status);

struct BackendWaitBridgeJob {
    work job;
    void *user_context;
    uint16_t slot_index;
    alignas(8) uint64_t target_seq;
};

WEAK int backend_wait_bridge_task(void *user_context, int /*idx*/, uint8_t *closure) {
    BackendWaitBridgeJob *bridge = (BackendWaitBridgeJob *)closure;
    TimelineSlot *slot = get_timeline_slot(bridge->slot_index);
    if (slot == nullptr || slot->ops == nullptr || slot->ops->wait_until == nullptr) {
        return halide_error_code_internal_error;
    }
    return slot->ops->wait_until(user_context, slot->backend_ctx,
                                 bridge->target_seq, HALIDE_ASYNC_WAIT_INFINITE);
}

WEAK void backend_wait_bridge_complete(void *ctx, int exit_status) {
    BackendWaitBridgeJob *bridge = (BackendWaitBridgeJob *)ctx;
    timeline_complete_seq(bridge->user_context, bridge->slot_index, bridge->target_seq, exit_status);
    free(bridge);
}

ALWAYS_INLINE int lookup_slot_error_locked(const TimelineSlot *slot, uint64_t seq) {
    uint32_t n = slot->error_count < timeline_error_ring_size ? slot->error_count : timeline_error_ring_size;
    for (uint32_t i = 0; i < n; i++) {
        if (slot->errors[i].seq == seq) {
            return slot->errors[i].code;
        }
    }
    return halide_error_code_success;
}

WEAK void maybe_recycle_virtual_slot_unlocked(TimelineSlot *slot) {
    ScopedMutexLock reg_guard(&timeline_registry.mutex);
    ScopedMutexLock slot_guard(&slot->lock);
    if (slot->is_virtual_pool_slot &&
        !slot->in_virtual_free_list &&
        slot->has_errors == 0 &&
        slot->completed_seq == slot->next_seq &&
        slot->continuations == nullptr) {
        slot->in_virtual_free_list = true;
        slot->next_free_virtual = timeline_registry.virtual_free_head;
        timeline_registry.virtual_free_head = slot->slot_index;
    }
}

WEAK void timeline_complete_seq(void *user_context, uint16_t slot_index, uint64_t seq, int status) {
    TimelineSlot *slot = get_timeline_slot(slot_index);
    if (slot == nullptr) {
        return;
    }

    AsyncContinuation *ready_head = nullptr;
    AsyncContinuation **ready_tail = &ready_head;
    bool try_recycle = false;

    {
        ScopedMutexLock guard(&slot->lock);
        if (status != halide_error_code_success && lookup_slot_error_locked(slot, seq) == halide_error_code_success) {
            uint32_t idx = slot->error_count % timeline_error_ring_size;
            slot->errors[idx].seq = seq;
            slot->errors[idx].code = status;
            slot->error_count++;
            int32_t flag = 1;
            Synchronization::atomic_store_release(&slot->has_errors, &flag);
        }
        if (seq > slot->completed_seq) {
            store_u64_release_locked(&slot->completed_seq, seq);
        }

        AsyncContinuation **curr = &slot->continuations;
        while (*curr != nullptr) {
            AsyncContinuation *node = *curr;
            if (node->target_seq <= slot->completed_seq) {
                *curr = node->next;
                node->next = nullptr;
                *ready_tail = node;
                ready_tail = &node->next;
            } else {
                curr = &node->next;
            }
        }

        if (slot->is_virtual_pool_slot &&
            slot->has_errors == 0 &&
            slot->completed_seq == slot->next_seq &&
            slot->continuations == nullptr) {
            try_recycle = true;
        }
    }

    while (ready_head != nullptr) {
        AsyncContinuation *next = ready_head->next;
        int cb_err = halide_error_code_success;
        int32_t any_err = 0;
        Synchronization::atomic_load_acquire(&slot->has_errors, &any_err);
        if (any_err != 0) {
            ScopedMutexLock guard(&slot->lock);
            cb_err = lookup_slot_error_locked(slot, ready_head->target_seq);
        }
        ready_head->fn(ready_head->user_context ? ready_head->user_context : user_context,
                       ready_head->ctx, cb_err);
        ready_head = next;
    }

    if (try_recycle) {
        maybe_recycle_virtual_slot_unlocked(slot);
    }
}

/** Query a single async ticket without blocking. */
WEAK int timeline_query_id(void *user_context, halide_async_id_t id, bool *out_done) {
    if (out_done == nullptr) {
        return halide_error_code_generic_error;
    }
    if (id == halide_async_id_ready) {
        *out_done = true;
        return halide_error_code_success;
    }

    uint16_t slot_idx = timeline_slot_index(id);
    uint64_t seq = timeline_seq(id);
    TimelineSlot *slot = get_timeline_slot(slot_idx);
    if (slot == nullptr || seq == 0) {
        *out_done = false;
        return halide_error_code_invalid_async_id;
    }

    uint64_t max_seq = load_u64_acquire(slot, &slot->next_seq);
    if (seq > max_seq) {
        *out_done = false;
        return halide_error_code_invalid_async_id;
    }

    uint64_t completed = load_u64_acquire(slot, &slot->completed_seq);
    if (completed < seq && slot->ops != nullptr && slot->ops->poll_completed != nullptr) {
        uint64_t polled_seq = 0;
        int poll_err = slot->ops->poll_completed(user_context, slot->backend_ctx, &polled_seq);
        if (poll_err != halide_error_code_success) {
            timeline_complete_seq(user_context, slot_idx, seq, poll_err);
        } else if (polled_seq > completed) {
            timeline_complete_seq(user_context, slot_idx, polled_seq, halide_error_code_success);
        }
        completed = load_u64_acquire(slot, &slot->completed_seq);
    }

    if (completed < seq) {
        *out_done = false;
        return halide_error_code_success;
    }

    *out_done = true;
    int32_t any_err = 0;
    Synchronization::atomic_load_acquire(&slot->has_errors, &any_err);
    if (any_err != 0) {
        ScopedMutexLock guard(&slot->lock);
        return lookup_slot_error_locked(slot, seq);
    }
    return halide_error_code_success;
}

/** Attach `cont` to `id` if `id` is still pending.
 * If `id` is already complete, sets `*out_attached = false`, stores any poison
 * error in `*out_done_err`, and does not touch `cont`.
 * If `id` is pending, links `cont` into `slot->continuations`, sets
 * `*out_attached = true`, and arms backend notification if needed.
 */
WEAK int timeline_attach_or_check(void *user_context,
                                  halide_async_id_t id,
                                  AsyncContinuation *cont,
                                  bool *out_attached,
                                  int *out_done_err) {
    *out_attached = false;
    *out_done_err = halide_error_code_success;
    if (id == halide_async_id_ready) {
        return halide_error_code_success;
    }

    uint16_t slot_idx = timeline_slot_index(id);
    uint64_t seq = timeline_seq(id);
    TimelineSlot *slot = get_timeline_slot(slot_idx);
    if (slot == nullptr || seq == 0) {
        return halide_error_code_invalid_async_id;
    }

    // Poll backend once outside lock if applicable.
    if (slot->ops != nullptr && slot->ops->poll_completed != nullptr) {
        bool done_check = false;
        int q_err = timeline_query_id(user_context, id, &done_check);
        if (done_check) {
            *out_done_err = q_err;
            return halide_error_code_success;
        }
    }

    bool spawn_bridge = false;
    bool call_arm_notify = false;

    {
        ScopedMutexLock guard(&slot->lock);
        if (seq > slot->next_seq) {
            return halide_error_code_invalid_async_id;
        }
        if (slot->completed_seq >= seq) {
            if (slot->has_errors != 0) {
                *out_done_err = lookup_slot_error_locked(slot, seq);
            }
            return halide_error_code_success;
        }

        cont->target_seq = seq;
        cont->next = slot->continuations;
        slot->continuations = cont;
        *out_attached = true;

        if (slot->ops != nullptr && seq > slot->bridged_seq) {
            slot->bridged_seq = seq;
            if (slot->ops->arm_notify != nullptr) {
                call_arm_notify = true;
            } else if (slot->ops->wait_until != nullptr) {
                spawn_bridge = true;
            }
        }
    }

    if (call_arm_notify) {
        int arm_err = slot->ops->arm_notify(user_context, slot_idx, slot->backend_ctx, seq);
        if (arm_err != halide_error_code_success) {
            timeline_complete_seq(user_context, slot_idx, seq, arm_err);
        }
    } else if (spawn_bridge) {
        BackendWaitBridgeJob *bridge = (BackendWaitBridgeJob *)malloc(sizeof(BackendWaitBridgeJob));
        if (bridge == nullptr) {
            int oom = halide_error_out_of_memory(user_context);
            timeline_complete_seq(user_context, slot_idx, seq, oom);
            return halide_error_code_success;
        }
        memset(bridge, 0, sizeof(BackendWaitBridgeJob));
        bridge->user_context = user_context;
        bridge->slot_index = slot_idx;
        bridge->target_seq = seq;
        bridge->job.task_fn = backend_wait_bridge_task;
        bridge->job.task.min = 0;
        bridge->job.task.extent = 1;
        bridge->job.task.closure = (uint8_t *)bridge;
        bridge->job.task.name = "halide_async_backend_wait_bridge";
        bridge->job.complete_async_fn = backend_wait_bridge_complete;
        bridge->job.complete_async_ctx = bridge;
        halide_enqueue_cpu_work_async(user_context, &bridge->job);
    }

    return halide_error_code_success;
}

ALWAYS_INLINE void clobber_async_ids(int count, halide_async_id_t *async_ids, halide_async_id_t new_id) {
    for (int i = 0; i < count; i++) {
        async_ids[i] = new_id;
    }
}

/** Deduplicate non-ready IDs in-place into `unique_out[0 .. *out_unique - 1]`
 * and validate that every ID refers to a valid allocated `(slot, seq)`.
 */
WEAK int collect_unique_dependencies(int count, const halide_async_id_t *async_ids,
                                     halide_async_id_t *unique_out, int *out_unique) {
    if (count < 0 || (count > 0 && async_ids == nullptr)) {
        return halide_error_code_generic_error;
    }
    int n = 0;
    for (int i = 0; i < count; i++) {
        halide_async_id_t id = async_ids[i];
        if (id == halide_async_id_ready) {
            continue;
        }
        uint16_t slot_idx = timeline_slot_index(id);
        uint64_t seq = timeline_seq(id);
        TimelineSlot *slot = get_timeline_slot(slot_idx);
        if (slot == nullptr || seq == 0 || seq > load_u64_acquire(slot, &slot->next_seq)) {
            return halide_error_code_invalid_async_id;
        }
        bool duplicate = false;
        for (int j = 0; j < n; j++) {
            if (unique_out[j] == id) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            unique_out[n++] = id;
        }
    }
    *out_unique = n;
    return halide_error_code_success;
}

struct VirtualJoinNode {
    int32_t pending_deps;
    int32_t first_error;
    uint16_t out_slot;
    alignas(8) uint64_t out_seq;
    void (*cleanup_fn)(void *user_context, void *cleanup_ctx);
    void *cleanup_ctx;
    AsyncContinuation edges[1];
};

WEAK void virtual_join_continuation_cb(void *user_context, void *ctx, int error_code) {
    VirtualJoinNode *node = (VirtualJoinNode *)ctx;
    if (error_code != halide_error_code_success) {
        int32_t expected = halide_error_code_success;
        Synchronization::atomic_cas_strong_sequentially_consistent(&node->first_error, &expected, &error_code);
    }
    int32_t remaining = Synchronization::atomic_sub_fetch_sequentially_consistent(&node->pending_deps, 1);
    if (remaining == 0) {
        if (node->cleanup_fn != nullptr) {
            node->cleanup_fn(user_context, node->cleanup_ctx);
        }
        int32_t final_err = halide_error_code_success;
        Synchronization::atomic_load_acquire(&node->first_error, &final_err);
        timeline_complete_seq(user_context, node->out_slot, node->out_seq, final_err);
        free(node);
    }
}

/** Shared helper for metadata-only operations (preserving upstream dependencies
 * without submitting device work) and deferred resource retirement (`free_async`,
 * `buffer_free_async`, `finalize_kernels_async`, suballocator retirement).
 */
WEAK int timeline_defer_cleanup(void *user_context,
                                int count, halide_async_id_t *async_ids,
                                void (*cleanup_fn)(void *user_context, void *cleanup_ctx),
                                void *cleanup_ctx) {
    if (count < 0 || (count > 0 && async_ids == nullptr)) {
        return halide_error_code_generic_error;
    }
    constexpr int inline_unique_deps = 16;
    halide_async_id_t stack_unique[inline_unique_deps];
    halide_async_id_t *unique_ids = (count <= inline_unique_deps) ?
                                        stack_unique :
                                        (halide_async_id_t *)malloc(sizeof(halide_async_id_t) * size_t(count));
    if (unique_ids == nullptr) {
        return halide_error_out_of_memory(user_context);
    }

    int num_unique = 0;
    int err = collect_unique_dependencies(count, async_ids, unique_ids, &num_unique);
    if (err != halide_error_code_success) {
        if (unique_ids != stack_unique) {
            free(unique_ids);
        }
        return err;
    }

    // Fast path: check which unique dependencies are still pending or poisoned.
    int num_pending = 0;
    halide_async_id_t first_poisoned_id = halide_async_id_ready;
    halide_async_id_t single_pending_id = halide_async_id_ready;
    for (int i = 0; i < num_unique; i++) {
        bool done = false;
        int q_err = timeline_query_id(user_context, unique_ids[i], &done);
        if (!done) {
            single_pending_id = unique_ids[i];
            num_pending++;
        } else if (q_err != halide_error_code_success && first_poisoned_id == halide_async_id_ready) {
            first_poisoned_id = unique_ids[i];
        }
    }

    if (num_pending == 0) {
        if (cleanup_fn != nullptr) {
            cleanup_fn(user_context, cleanup_ctx);
        }
        clobber_async_ids(count, async_ids, first_poisoned_id);
        if (unique_ids != stack_unique) {
            free(unique_ids);
        }
        return halide_error_code_success;
    }

    // Metadata-only op with no cleanup action and exactly 1 pending dependency
    // (and no separate poisoned ID): preserve that pending ID unchanged!
    if (cleanup_fn == nullptr && num_pending == 1 && first_poisoned_id == halide_async_id_ready) {
        clobber_async_ids(count, async_ids, single_pending_id);
        if (unique_ids != stack_unique) {
            free(unique_ids);
        }
        return halide_error_code_success;
    }

    TimelineSlot *vslot = nullptr;
    err = allocate_timeline_slot(user_context, nullptr, nullptr, nullptr, /*is_virtual_pool_slot=*/true, &vslot);
    if (err != halide_error_code_success) {
        if (unique_ids != stack_unique) {
            free(unique_ids);
        }
        return err;
    }

    uint64_t out_seq = 0;
    {
        ScopedMutexLock guard(&vslot->lock);
        out_seq = vslot->next_seq + 1;
        store_u64_release_locked(&vslot->next_seq, out_seq);
    }

    size_t alloc_bytes = sizeof(VirtualJoinNode) + (num_unique > 1 ? size_t(num_unique - 1) * sizeof(AsyncContinuation) : 0);
    VirtualJoinNode *node = (VirtualJoinNode *)malloc(alloc_bytes);
    if (node == nullptr) {
        if (unique_ids != stack_unique) {
            free(unique_ids);
        }
        int oom = halide_error_out_of_memory(user_context);
        timeline_complete_seq(user_context, vslot->slot_index, out_seq, oom);
        return oom;
    }
    memset(node, 0, alloc_bytes);
    node->pending_deps = 1;  // +1 setup hold until all edges are attached
    node->first_error = halide_error_code_success;
    node->out_slot = vslot->slot_index;
    node->out_seq = out_seq;
    node->cleanup_fn = cleanup_fn;
    node->cleanup_ctx = cleanup_ctx;

    for (int i = 0; i < num_unique; i++) {
        AsyncContinuation *edge = &node->edges[i];
        edge->fn = virtual_join_continuation_cb;
        edge->user_context = user_context;
        edge->ctx = node;

        Synchronization::atomic_add_fetch_sequentially_consistent(&node->pending_deps, 1);
        bool attached = false;
        int done_err = halide_error_code_success;
        timeline_attach_or_check(user_context, unique_ids[i], edge, &attached, &done_err);
        if (!attached) {
            if (done_err != halide_error_code_success) {
                int32_t expected = halide_error_code_success;
                Synchronization::atomic_cas_strong_sequentially_consistent(&node->first_error, &expected, &done_err);
            }
            Synchronization::atomic_sub_fetch_sequentially_consistent(&node->pending_deps, 1);
        }
    }

    halide_async_id_t out_id = make_timeline_id(vslot->slot_index, out_seq);
    clobber_async_ids(count, async_ids, out_id);

    // Drop the +1 setup hold; if all dependencies finished concurrently, fire now.
    virtual_join_continuation_cb(user_context, node, halide_error_code_success);

    if (unique_ids != stack_unique) {
        free(unique_ids);
    }
    return halide_error_code_success;
}

struct StackWaitState {
    halide_mutex mutex;
    halide_cond cond;
    int32_t remaining_for_all;
    int32_t in_flight_callbacks;
    bool any_completed;
};

struct WaitEdge {
    AsyncContinuation cont;
    uint16_t slot_index;
    StackWaitState *state;
    bool attached;
};

WEAK void host_wait_continuation_cb(void * /*user_context*/, void *ctx, int /*error_code*/) {
    WaitEdge *edge = (WaitEdge *)ctx;
    StackWaitState *state = edge->state;
    halide_mutex_lock(&state->mutex);
    state->any_completed = true;
    state->remaining_for_all--;
    state->in_flight_callbacks--;
    halide_cond_broadcast(&state->cond);
    halide_mutex_unlock(&state->mutex);
}

WEAK int timeline_wait_ids(void *user_context, int count, halide_async_id_t *async_ids,
                           uint32_t flags, uint64_t timeout_ns) {
    if (count < 0 || (count > 0 && async_ids == nullptr)) {
        return halide_error_code_generic_error;
    }
    if (count == 0) {
        return halide_error_code_success;
    }

    const bool wait_any = (flags & halide_async_wait_any) != 0;

    // Validate all IDs and perform an initial non-blocking poll pass.
    int first_error = halide_error_code_success;
    bool saw_non_ready_input = false;
    bool saw_completed_input = false;
    int pending_entries = 0;

    for (int i = 0; i < count; i++) {
        halide_async_id_t id = async_ids[i];
        if (id == halide_async_id_ready) {
            continue;
        }
        saw_non_ready_input = true;
        bool done = false;
        int q_err = timeline_query_id(user_context, id, &done);
        if (q_err == halide_error_code_invalid_async_id) {
            return q_err;
        }
        if (done) {
            saw_completed_input = true;
            async_ids[i] = halide_async_id_ready;
            if (q_err != halide_error_code_success && first_error == halide_error_code_success) {
                first_error = q_err;
            }
        } else {
            pending_entries++;
        }
    }

    if (!saw_non_ready_input || pending_entries == 0 || (wait_any && saw_completed_input)) {
        return first_error;
    }
    if (timeout_ns == 0) {
        return halide_error_code_async_timeout;
    }

    // Collect deduplicated pending IDs to wait on.
    constexpr int inline_wait_edges = 16;
    halide_async_id_t stack_unique[inline_wait_edges];
    WaitEdge stack_edges[inline_wait_edges];

    halide_async_id_t *unique_ids = (count <= inline_wait_edges) ?
                                        stack_unique :
                                        (halide_async_id_t *)malloc(sizeof(halide_async_id_t) * size_t(count));
    if (unique_ids == nullptr) {
        return halide_error_out_of_memory(user_context);
    }

    int num_unique = 0;
    int err = collect_unique_dependencies(count, async_ids, unique_ids, &num_unique);
    if (err != halide_error_code_success) {
        if (unique_ids != stack_unique) {
            free(unique_ids);
        }
        return err;
    }

    // Single-slot native backend wait fast path when backend provides wait_until.
    if (num_unique == 1) {
        TimelineSlot *only_slot = get_timeline_slot(timeline_slot_index(unique_ids[0]));
        if (only_slot != nullptr && only_slot->ops != nullptr && only_slot->ops->wait_until != nullptr) {
            uint64_t target_seq = timeline_seq(unique_ids[0]);
            int w_err = only_slot->ops->wait_until(user_context, only_slot->backend_ctx, target_seq, timeout_ns);
            if (unique_ids != stack_unique) {
                free(unique_ids);
            }
            if (w_err == halide_error_code_async_timeout) {
                return first_error != halide_error_code_success ? first_error : w_err;
            }
            timeline_complete_seq(user_context, only_slot->slot_index, target_seq, w_err);
            for (int i = 0; i < count; i++) {
                bool done = false;
                int q_err = timeline_query_id(user_context, async_ids[i], &done);
                if (done) {
                    async_ids[i] = halide_async_id_ready;
                    if (q_err != halide_error_code_success && first_error == halide_error_code_success) {
                        first_error = q_err;
                    }
                }
            }
            return first_error;
        }
    }

    WaitEdge *edges = (num_unique <= inline_wait_edges) ?
                          stack_edges :
                          (WaitEdge *)malloc(sizeof(WaitEdge) * size_t(num_unique));
    if (edges == nullptr) {
        if (unique_ids != stack_unique) {
            free(unique_ids);
        }
        return halide_error_out_of_memory(user_context);
    }
    memset(edges, 0, sizeof(WaitEdge) * size_t(num_unique));

    StackWaitState wait_state = {};
    for (int i = 0; i < num_unique; i++) {
        edges[i].slot_index = timeline_slot_index(unique_ids[i]);
        edges[i].state = &wait_state;
        edges[i].cont.fn = host_wait_continuation_cb;
        edges[i].cont.user_context = user_context;
        edges[i].cont.ctx = &edges[i];

        halide_mutex_lock(&wait_state.mutex);
        wait_state.remaining_for_all++;
        wait_state.in_flight_callbacks++;
        halide_mutex_unlock(&wait_state.mutex);

        bool attached = false;
        int done_err = halide_error_code_success;
        timeline_attach_or_check(user_context, unique_ids[i], &edges[i].cont, &attached, &done_err);
        edges[i].attached = attached;
        if (!attached) {
            halide_mutex_lock(&wait_state.mutex);
            wait_state.any_completed = true;
            wait_state.remaining_for_all--;
            wait_state.in_flight_callbacks--;
            halide_mutex_unlock(&wait_state.mutex);
        }
    }

    bool timed_out = false;
    if (timeout_ns == HALIDE_ASYNC_WAIT_INFINITE) {
        halide_mutex_lock(&wait_state.mutex);
        while (!(wait_any ? wait_state.any_completed : (wait_state.remaining_for_all == 0))) {
            halide_cond_wait(&wait_state.cond, &wait_state.mutex);
        }
        halide_mutex_unlock(&wait_state.mutex);
    } else {
        halide_start_clock(user_context);
        int64_t start_ns = halide_current_time_ns(user_context);
        int spins = 0;
        while (true) {
            halide_mutex_lock(&wait_state.mutex);
            bool satisfied = wait_any ? wait_state.any_completed : (wait_state.remaining_for_all == 0);
            halide_mutex_unlock(&wait_state.mutex);
            if (satisfied) {
                break;
            }
            int64_t elapsed = halide_current_time_ns(user_context) - start_ns;
            if (elapsed >= 0 && uint64_t(elapsed) >= timeout_ns) {
                timed_out = true;
                break;
            }
            if (spins++ < 32) {
                halide_thread_yield();
            } else {
                uint64_t rem_ns = timeout_ns - uint64_t(elapsed > 0 ? elapsed : 0);
                int sleep_us = rem_ns > 200000ULL ? 100 : int(rem_ns / 1000ULL);
                if (sleep_us > 0) {
                    halide_sleep_us(user_context, sleep_us);
                } else {
                    halide_thread_yield();
                }
            }
        }
    }

    // Detach any continuations that have not yet fired (needed for wait_any or
    // finite timeout) and drain any concurrently executing callbacks so stack
    // memory is completely quiescent before returning.
    for (int i = 0; i < num_unique; i++) {
        if (!edges[i].attached) {
            continue;
        }
        TimelineSlot *slot = get_timeline_slot(edges[i].slot_index);
        bool unlinked = false;
        if (slot != nullptr) {
            ScopedMutexLock guard(&slot->lock);
            AsyncContinuation **curr = &slot->continuations;
            while (*curr != nullptr) {
                if (*curr == &edges[i].cont) {
                    *curr = edges[i].cont.next;
                    edges[i].cont.next = nullptr;
                    unlinked = true;
                    break;
                }
                curr = &(*curr)->next;
            }
        }
        if (unlinked) {
            halide_mutex_lock(&wait_state.mutex);
            wait_state.in_flight_callbacks--;
            halide_mutex_unlock(&wait_state.mutex);
        }
    }

    halide_mutex_lock(&wait_state.mutex);
    while (wait_state.in_flight_callbacks > 0) {
        halide_cond_wait(&wait_state.cond, &wait_state.mutex);
    }
    halide_mutex_unlock(&wait_state.mutex);

    if (edges != stack_edges) {
        free(edges);
    }
    if (unique_ids != stack_unique) {
        free(unique_ids);
    }

    // Harvest completion and poison states, clobbering every completed entry to ready.
    bool any_newly_completed = saw_completed_input;
    int still_pending = 0;
    for (int i = 0; i < count; i++) {
        halide_async_id_t id = async_ids[i];
        if (id == halide_async_id_ready) {
            continue;
        }
        bool done = false;
        int q_err = timeline_query_id(user_context, id, &done);
        if (done) {
            any_newly_completed = true;
            async_ids[i] = halide_async_id_ready;
            if (q_err != halide_error_code_success && first_error == halide_error_code_success) {
                first_error = q_err;
            }
        } else {
            still_pending++;
        }
    }

    if (first_error != halide_error_code_success) {
        return first_error;
    }
    if (timed_out && (wait_any ? !any_newly_completed : (still_pending > 0))) {
        return halide_error_code_async_timeout;
    }
    return halide_error_code_success;
}

}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

extern "C" {

WEAK int halide_defer_cleanup_async(void *user_context,
                                    int count, halide_async_id_t *async_ids,
                                    void (*cleanup_fn)(void *user_context, void *cleanup_ctx),
                                    void *cleanup_ctx) {
    return Halide::Runtime::Internal::timeline_defer_cleanup(
        user_context, count, async_ids, cleanup_fn, cleanup_ctx);
}

}  // extern "C"

#endif  // HALIDE_RUNTIME_ASYNC_TIMELINE_H
