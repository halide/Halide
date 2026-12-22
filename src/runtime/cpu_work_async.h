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

    // The tasks not yet claimed, as offsets from task.min. Non-serial jobs with
    // at most max_bitmask_tasks tasks use a bitmask, and claimed starts at
    // task.extent. Other jobs claim tasks in order by incrementing claimed.
    // Both are updated atomically, so that tasks of simple jobs can be claimed
    // without the lock.
    uintptr_t unclaimed_tasks;
    int claimed;

    // The number of threads holding a reference to this job. They may be
    // running one of its tasks, or about to look for one. Changed atomically.
    // Threads only take a reference with the lock held, after checking that
    // the job has unclaimed tasks.
    int active_workers;

    int exit_status;
    int next_semaphore;

    // Optional completion hook for non-blocking jobs submitted via
    // halide_enqueue_cpu_work_async. Null for synchronous stack-owned jobs.
    halide_complete_cpu_work_async_t complete_async_fn;
    void *complete_async_ctx;
    int promised_threads;

    ALWAYS_INLINE void init(void *uc, work *parent,
                            halide_complete_cpu_work_async_t async_fn = nullptr,
                            void *async_ctx = nullptr);
    ALWAYS_INLINE bool simple() const;
    ALWAYS_INLINE bool make_runnable();
    ALWAYS_INLINE bool has_unclaimed_tasks();
    ALWAYS_INLINE bool running();
    ALWAYS_INLINE int claim_task(int preferred);
    ALWAYS_INLINE void claim_serial_tasks(int end);
    ALWAYS_INLINE void claimed_last_task();
    ALWAYS_INLINE void fail(int result);
};

}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

extern "C" {

WEAK int halide_enqueue_cpu_work_async(void *user_context, Halide::Runtime::Internal::work *job);

}  // extern "C"

#endif  // HALIDE_RUNTIME_CPU_WORK_ASYNC_H
