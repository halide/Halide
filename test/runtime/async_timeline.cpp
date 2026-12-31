#include "HalideRuntime.h"

#include "async_timeline.h"
#include "common.h"

using namespace Halide::Runtime::Internal;

extern "C" {

// Minimal freestanding stubs for single-threaded runtime_internal unit testing.
WEAK void halide_cond_broadcast(halide_cond *) {
}

WEAK void halide_cond_signal(halide_cond *) {
}

WEAK void halide_cond_wait(halide_cond *, halide_mutex *) {
}

WEAK void halide_thread_yield() {
}

WEAK int halide_start_clock(void *) {
    return 0;
}

WEAK int64_t halide_current_time_ns(void *) {
    static int64_t fake_ns = 0;
    fake_ns += 1000000;  // +1 ms per call
    return fake_ns;
}

WEAK void halide_sleep_us(void *, int) {
}

WEAK int halide_error_out_of_memory(void *user_context) {
    return halide_error_code_out_of_memory;
}

WEAK bool halide_default_semaphore_try_acquire(halide_semaphore_t *, int) {
    return true;
}

WEAK int halide_enqueue_cpu_work_async(void *user_context, work *job) {
    int res = halide_error_code_success;
    if (job->task.extent > 0 && job->task_fn != nullptr) {
        for (int i = job->task.min; i < job->task.min + job->task.extent; i++) {
            res = job->task_fn(user_context, i, job->task.closure);
            if (res != halide_error_code_success) {
                break;
            }
        }
    }
    if (job->complete_async_fn != nullptr) {
        auto fn = job->complete_async_fn;
        void *ctx = job->complete_async_ctx;
        job->complete_async_fn = nullptr;
        job->complete_async_ctx = nullptr;
        fn(ctx, res);
    }
    return halide_error_code_success;
}

}  // extern "C"

namespace {

struct MockGpuDeviceTimeline {
    uint64_t hw_completed_seq = 0;
    uint64_t wait_calls = 0;
    uint64_t notify_armed_seq = 0;
    uint16_t slot_index = 0;
};

int mock_poll_completed(void *, void *backend_ctx, uint64_t *out_seq) {
    auto *dev = (MockGpuDeviceTimeline *)backend_ctx;
    *out_seq = dev->hw_completed_seq;
    return halide_error_code_success;
}

int mock_wait_until(void *, void *backend_ctx, uint64_t target_seq, uint64_t timeout_ns) {
    auto *dev = (MockGpuDeviceTimeline *)backend_ctx;
    dev->wait_calls++;
    if (timeout_ns == 0 && dev->hw_completed_seq < target_seq) {
        return halide_error_code_async_timeout;
    }
    dev->hw_completed_seq = target_seq;
    return halide_error_code_success;
}

int mock_arm_notify(void *, uint16_t slot_index, void *backend_ctx, uint64_t target_seq) {
    auto *dev = (MockGpuDeviceTimeline *)backend_ctx;
    dev->slot_index = slot_index;
    dev->notify_armed_seq = target_seq;
    return halide_error_code_success;
}

struct CleanupCounter {
    int calls = 0;
    int last_observed = 0;
};

void record_cleanup(void *, void *ctx) {
    auto *c = (CleanupCounter *)ctx;
    c->calls++;
}

}  // namespace

int main(int argc, char **argv) {
    void *ctx = (void *)1;

    // 1. Ticket bit-packing and invalid-ID rejection.
    {
        halide_async_id_t ready = halide_async_id_ready;
        bool done = false;
        HALIDE_CHECK(ctx, timeline_query_id(ctx, ready, &done) == halide_error_code_success);
        HALIDE_CHECK(ctx, done);

        halide_async_id_t bogus = make_timeline_id(9999, 1);
        HALIDE_CHECK(ctx, timeline_query_id(ctx, bogus, &done) == halide_error_code_invalid_async_id);
        HALIDE_CHECK(ctx, !done);

        halide_async_id_t id = make_timeline_id(0xBEEF, 0x123456789ABCULL);
        HALIDE_CHECK(ctx, timeline_slot_index(id) == 0xBEEF);
        HALIDE_CHECK(ctx, timeline_seq(id) == 0x123456789ABCULL);
    }

    // 2. Lazy slab growth across >300 timeline slots.
    {
        TimelineSlot *first_slot = nullptr;
        TimelineSlot *cross_slab_slot = nullptr;
        for (int i = 0; i < 300; i++) {
            TimelineSlot *s = nullptr;
            HALIDE_CHECK(ctx, allocate_timeline_slot(ctx, nullptr, nullptr, nullptr, false, &s) == 0);
            if (i == 0) {
                first_slot = s;
            }
            if (i == 299) {
                cross_slab_slot = s;
            }
        }
        HALIDE_CHECK(ctx, first_slot != nullptr && cross_slab_slot != nullptr);
        HALIDE_CHECK(ctx, cross_slab_slot->slot_index >= 300);
    }

    // 3. Virtual-slot recycling without ABA sequence reset across 1,000 cycles.
    {
        uint32_t allocated_before = timeline_registry.slots_allocated;
        uint16_t recycled_slot_idx = 0;
        uint64_t prev_seq = 0;
        for (int iter = 0; iter < 1000; iter++) {
            TimelineSlot *vslot = nullptr;
            HALIDE_CHECK(ctx, allocate_timeline_slot(ctx, nullptr, nullptr, nullptr, true, &vslot) == 0);
            if (iter == 0) {
                recycled_slot_idx = vslot->slot_index;
            } else {
                HALIDE_CHECK(ctx, vslot->slot_index == recycled_slot_idx);
            }
            uint64_t seq = ++vslot->next_seq;
            HALIDE_CHECK(ctx, seq > prev_seq);
            prev_seq = seq;

            halide_async_id_t ticket = make_timeline_id(vslot->slot_index, seq);
            bool done = true;
            HALIDE_CHECK(ctx, timeline_query_id(ctx, ticket, &done) == 0 && !done);

            timeline_complete_seq(ctx, vslot->slot_index, seq, halide_error_code_success);
            HALIDE_CHECK(ctx, timeline_query_id(ctx, ticket, &done) == 0 && done);
        }
        // Only at most 1 new slot was needed for 1,000 sequential virtual fences!
        HALIDE_CHECK(ctx, timeline_registry.slots_allocated <= allocated_before + 1);
    }

    // 4. Dependency deduplication, clobber-all, deferred cleanup, and poison preservation.
    {
        TimelineSlot *s1 = nullptr;
        TimelineSlot *s2 = nullptr;
        HALIDE_CHECK(ctx, allocate_timeline_slot(ctx, nullptr, nullptr, nullptr, false, &s1) == 0);
        HALIDE_CHECK(ctx, allocate_timeline_slot(ctx, nullptr, nullptr, nullptr, false, &s2) == 0);

        s1->next_seq = 2;
        s2->next_seq = 2;
        halide_async_id_t s1_t2 = make_timeline_id(s1->slot_index, 2);
        halide_async_id_t s2_t1 = make_timeline_id(s2->slot_index, 1);
        halide_async_id_t s2_t2 = make_timeline_id(s2->slot_index, 2);

        halide_async_id_t raw_deps[4] = {s1_t2, halide_async_id_ready, s1_t2, s2_t1};
        halide_async_id_t unique[4] = {};
        int num_unique = 0;
        HALIDE_CHECK(ctx, collect_unique_dependencies(4, raw_deps, unique, &num_unique) == 0);
        HALIDE_CHECK(ctx, num_unique == 2);
        HALIDE_CHECK(ctx, unique[0] == s1_t2 && unique[1] == s2_t1);

        CleanupCounter counter;
        HALIDE_CHECK(ctx, halide_defer_cleanup_async(ctx, 4, raw_deps, record_cleanup, &counter) == 0);
        // All 4 entries must be clobbered with the same join ticket, and cleanup must wait.
        HALIDE_CHECK(ctx, raw_deps[0] != halide_async_id_ready);
        HALIDE_CHECK(ctx, raw_deps[0] == raw_deps[1] && raw_deps[1] == raw_deps[2] && raw_deps[2] == raw_deps[3]);
        HALIDE_CHECK(ctx, counter.calls == 0);

        // Complete s1 up to seq 2 (healthy) and poison s2 at seq 1: cleanup MUST still run,
        // and the join ticket must surface the poison error!
        timeline_complete_seq(ctx, s1->slot_index, 2, halide_error_code_success);
        HALIDE_CHECK(ctx, counter.calls == 0);
        timeline_complete_seq(ctx, s2->slot_index, 1, halide_error_code_requirement_failed);
        HALIDE_CHECK(ctx, counter.calls == 1);

        bool done = false;
        HALIDE_CHECK(ctx, timeline_query_id(ctx, raw_deps[0], &done) == halide_error_code_requirement_failed);
        HALIDE_CHECK(ctx, done);

        // Independent later sequence s2_t2 (seq 2) on s2 succeeds without inheriting seq 1's failure!
        timeline_complete_seq(ctx, s2->slot_index, 2, halide_error_code_success);
        HALIDE_CHECK(ctx, timeline_query_id(ctx, s2_t2, &done) == halide_error_code_success && done);

        // Subsequent synchronous cleanup on an already-poisoned ticket must run cleanup AND preserve poison!
        CleanupCounter counter2;
        HALIDE_CHECK(ctx, halide_defer_cleanup_async(ctx, 4, raw_deps, record_cleanup, &counter2) == 0);
        HALIDE_CHECK(ctx, counter2.calls == 1);
        HALIDE_CHECK(ctx, timeline_query_id(ctx, raw_deps[0], &done) == halide_error_code_requirement_failed);

        // Waiting harvests the error and clobbers all entries to ready (0).
        HALIDE_CHECK(ctx, timeline_wait_ids(ctx, 4, raw_deps, halide_async_wait_all, HALIDE_ASYNC_WAIT_INFINITE) ==
                              halide_error_code_requirement_failed);
        for (halide_async_id_t dep : raw_deps) {
            HALIDE_CHECK(ctx, dep == halide_async_id_ready);
        }
    }

    // 5. GPU Backend Ops: timeline_resolve, poll_completed, arm_notify, and wait_until bridge.
    {
        halide_async_interface_t dummy_gpu_iface = {};
        MockGpuDeviceTimeline callback_gpu;
        AsyncTimelineBackendOps callback_ops = {mock_poll_completed, mock_wait_until, mock_arm_notify};

        TimelineSlot *gpu_slot = nullptr;
        HALIDE_CHECK(ctx, allocate_timeline_slot(ctx, &dummy_gpu_iface, &callback_gpu, &callback_ops, false, &gpu_slot) == 0);
        gpu_slot->next_seq = 5;
        halide_async_id_t gpu_id = make_timeline_id(gpu_slot->slot_index, 5);

        const halide_async_interface_t *resolved_iface = nullptr;
        void *resolved_ctx = nullptr;
        uint64_t resolved_seq = 0;
        HALIDE_CHECK(ctx, timeline_resolve(gpu_id, &resolved_iface, &resolved_ctx, &resolved_seq) == 0);
        HALIDE_CHECK(ctx, resolved_iface == &dummy_gpu_iface && resolved_ctx == &callback_gpu && resolved_seq == 5);

        bool done = false;
        HALIDE_CHECK(ctx, timeline_query_id(ctx, gpu_id, &done) == 0 && !done);

        CleanupCounter cont_counter;
        halide_async_id_t dep = gpu_id;
        HALIDE_CHECK(ctx, halide_defer_cleanup_async(ctx, 1, &dep, record_cleanup, &cont_counter) == 0);
        HALIDE_CHECK(ctx, callback_gpu.notify_armed_seq == 5);
        HALIDE_CHECK(ctx, cont_counter.calls == 0);

        // Simulate GPU driver callback signaling seq 5.
        callback_gpu.hw_completed_seq = 5;
        timeline_complete_seq(ctx, gpu_slot->slot_index, 5, halide_error_code_success);
        HALIDE_CHECK(ctx, cont_counter.calls == 1);

        // Poll/wait-only GPU (e.g. Vulkan style: arm_notify == nullptr, wait_until != nullptr).
        MockGpuDeviceTimeline wait_only_gpu;
        AsyncTimelineBackendOps wait_only_ops = {mock_poll_completed, mock_wait_until, nullptr};
        TimelineSlot *vk_slot = nullptr;
        HALIDE_CHECK(ctx, allocate_timeline_slot(ctx, &dummy_gpu_iface, &wait_only_gpu, &wait_only_ops, false, &vk_slot) == 0);
        vk_slot->next_seq = 3;
        halide_async_id_t vk_id = make_timeline_id(vk_slot->slot_index, 3);

        CleanupCounter vk_bridge_counter;
        HALIDE_CHECK(ctx, halide_defer_cleanup_async(ctx, 1, &vk_id, record_cleanup, &vk_bridge_counter) == 0);
        HALIDE_CHECK(ctx, wait_only_gpu.wait_calls == 1);
        HALIDE_CHECK(ctx, vk_bridge_counter.calls == 1);
    }

    print(ctx) << "Success!\n";
    return 0;
}
