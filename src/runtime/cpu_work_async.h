#ifndef HALIDE_RUNTIME_CPU_WORK_ASYNC_H
#define HALIDE_RUNTIME_CPU_WORK_ASYNC_H

#include "HalideRuntime.h"
#include "runtime_internal.h"

namespace Halide {
namespace Runtime {
namespace Internal {

typedef void (*halide_complete_cpu_work_async_t)(void *ctx, int exit_status);

struct work {
    halide_parallel_task_t task;

    // If we come in to the task system via do_par_for we just have a
    // halide_task_t, not a halide_loop_task_t.
    halide_task_t task_fn;

    work *next_job;
    work *siblings;
    int sibling_count;
    work *parent_job;
    int threads_reserved;

    void *user_context;
    int active_workers;
    int exit_status;
    int next_semaphore;
    // Whether the owner thread is sleeping on wake_owners.
    bool owner_is_sleeping;

    // Optional completion hook for non-blocking jobs submitted via
    // halide_enqueue_cpu_work_async. Null for synchronous stack-owned jobs.
    halide_complete_cpu_work_async_t complete_async_fn;
    void *complete_async_ctx;
    int promised_threads;

    ALWAYS_INLINE bool make_runnable() {
        for (; next_semaphore < task.num_semaphores; next_semaphore++) {
            if (!halide_default_semaphore_try_acquire(task.semaphores[next_semaphore].semaphore,
                                                      task.semaphores[next_semaphore].count)) {
                // Note that we don't release the semaphores already
                // acquired. We never have two consumers contending
                // over the same semaphore, so it's not helpful to do
                // so.
                return false;
            }
        }
        // Future iterations of this task need to acquire the semaphores from scratch.
        next_semaphore = 0;
        return true;
    }

    ALWAYS_INLINE bool running() const {
        return task.extent || active_workers;
    }
};

}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

extern "C" {

WEAK int halide_enqueue_cpu_work_async(void *user_context, Halide::Runtime::Internal::work *job);

}  // extern "C"

#endif  // HALIDE_RUNTIME_CPU_WORK_ASYNC_H
