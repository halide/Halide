#include "cpu_work_async.h"

#ifndef EXTENDED_DEBUG
#define EXTENDED_DEBUG 0
#endif

#if EXTENDED_DEBUG
#define log_message(stuff)                                                     \
    do {                                                                       \
        print(nullptr) << halide_current_thread_id() << ": " << stuff << "\n"; \
    } while (0)
#else
#define log_message(stuff) \
    do { /*nothing*/       \
    } while (0)
#endif

namespace Halide {
namespace Runtime {
namespace Internal {

// The process-wide keep-awake reference count; see
// halide_thread_pool_keep_awake. It lives outside work_queue so that
// halide_shutdown_thread_pool, which resets work_queue, doesn't drop
// references that are still held.
WEAK int keep_awake_count = 0;

// While the keep-awake count is held, how many times an idle thread polls for
// work (each poll calls halide_thread_yield) before going to sleep anyway. This
// is a backstop against leaked references and against taking cores from other
// thread pools for long periods. Waking a thread costs tens of microseconds, so
// once a thread has been idle for a few milliseconds, spinning any longer saves
// at most about 1% of the idle time. With a halide_thread_yield that costs
// about a microsecond (a sched_yield-style syscall), this is a few
// milliseconds.
constexpr int keep_awake_max_spins = 1 << 12;

ALWAYS_INLINE bool keep_awake_held() {
    int count;
    Synchronization::atomic_load_relaxed(&keep_awake_count, &count);
    return count > 0;
}

// A condition variable, augmented with a bit of spinning on an atomic counter
// before going to sleep for real. This helps reduce overhead at the end of a
// parallel for loop when idle worker threads are waiting for other threads to
// finish so that the next parallel for loop can begin.
struct halide_cond_with_spinning {
    halide_cond cond;
    uintptr_t counter;

    void wait(halide_mutex *mutex) {
        // First spin for a bit, checking the counter for another thread to bump
        // it. While the keep-awake count is held, keep spinning (up to
        // keep_awake_max_spins) instead of going to sleep.
        uintptr_t initial;
        Synchronization::atomic_load_relaxed(&counter, &initial);
        halide_mutex_unlock(mutex);
        for (int spin = 0;
             spin < 40 || (spin < keep_awake_max_spins && keep_awake_held());
             spin++) {
            halide_thread_yield();
            uintptr_t current;
            Synchronization::atomic_load_relaxed(&counter, &current);
            if (current != initial) {
                halide_mutex_lock(mutex);
                return;
            }
        }

        // Give up on spinning and relock the mutex preparing to sleep for real.
        halide_mutex_lock(mutex);

        // Check one final time with the lock held. This guarantees we won't
        // miss an increment of the counter because it is only ever incremented
        // with the lock held.
        uintptr_t current;
        Synchronization::atomic_load_relaxed(&counter, &current);
        if (current != initial) {
            return;
        }

        halide_cond_wait(&cond, mutex);
    }

    void broadcast() {
        // Release any spinning waiters
        Synchronization::atomic_fetch_add_acquire_release(&counter, (uintptr_t)1);

        // Release any sleeping waiters
        halide_cond_broadcast(&cond);
    }

    // Note that this cond var variant doesn't have signal(), because it always
    // wakes all spinning waiters.
};

// A thread that stalls on a job it owns may start tasks belonging to other
// parallel regions rather than idle, but doing so nests a new owned job inside
// the one it is already waiting on, and that stack frame can't unwind until the
// new job completes. Bounding how many jobs a thread may have stalled at once
// lets it start one more instance of an outer loop it is already inside, but
// not an unbounded number of them. Descending without stalling is already
// bounded, because it can only go one level deeper into the loop nest.
constexpr int max_stalled_jobs = 2;

// Which entry of work_queue.stalled_jobs belongs to the calling thread. Thread
// ids are dense on some platforms and multiples of four on others, so mix them
// before taking the low bits. Two threads may share an entry, which can only
// cause one of them to decline to start a job it could have run.
ALWAYS_INLINE int stalled_jobs_slot() {
    static_assert(MAX_THREADS <= 256 && (MAX_THREADS & (MAX_THREADS - 1)) == 0,
                  "MAX_THREADS must be a power of two no greater than 256.");
    const uint32_t id = (uint32_t)halide_current_thread_id();
    return (int)(((id * (uint32_t)2654435761) >> 24) & (MAX_THREADS - 1));
}

ALWAYS_INLINE int clamp_num_threads(int threads) {
    if (threads > MAX_THREADS) {
        return MAX_THREADS;
    } else if (threads < 1) {
        return 1;
    } else {
        return threads;
    }
}

WEAK int default_desired_num_threads() {
    char *threads_str = getenv("HL_NUM_THREADS");
    if (!threads_str) {
        // Legacy name for HL_NUM_THREADS
        threads_str = getenv("HL_NUMTHREADS");
    }
    return threads_str ?
               atoi(threads_str) :
               halide_host_cpu_count();
}

// The work queue and thread pool is weak, so one big work queue is shared by all halide functions
struct work_queue_t {
    // all fields are protected by this mutex.
    halide_mutex mutex;

    // The desired number threads doing work (HL_NUM_THREADS).
    int desired_threads_working;

    // All fields after this must be zero in the initial state. See assert_zeroed
    // Field serves both to mark the offset in struct and as layout padding.
    int zero_marker;

    // Singly linked list for job stack
    work *jobs;

    // The number threads created
    int threads_created;

    // Workers sleep on one of two condition variables, to make it
    // easier to wake up the right number if a small number of tasks
    // are enqueued. There are A-team workers and B-team workers. The
    // following variables track the current size and the desired size
    // of the A team.
    int a_team_size, target_a_team_size;

    // The condition variables that workers and owners sleep on. We
    // may want to wake them up independently. Any code that may
    // invalidate any of the reasons a worker or owner may have slept
    // must signal or broadcast the appropriate condition variable.
    halide_cond_with_spinning wake_a_team, wake_b_team, wake_owners;

    // A separate channel for workers that found a job they could run but
    // for an unavailable semaphore. This is distinct from the A/B teams,
    // which model idle capacity (no runnable work): a worker here is
    // blocked on an external event, not idle. Keeping it separate lets a
    // semaphore release wake exactly the workers waiting on a semaphore,
    // without a thundering herd of genuinely-idle workers waking only to
    // rescan and go back to sleep.
    halide_cond_with_spinning wake_from_semaphore;

    // The number of sleeping workers and owners. An over-estimate - a
    // waking-up thread may not have decremented this yet.
    int workers_sleeping, owners_sleeping;

    // The number of workers parked on wake_from_semaphore. A subset of
    // workers_sleeping (those threads are also counted there, so the A/B
    // team bookkeeping is undisturbed).
    int workers_parked_on_semaphore;

    // Keep track of threads so they can be joined at shutdown
    halide_thread *threads[MAX_THREADS];

    // Global flags indicating the threadpool should shut down, and
    // whether the thread pool has been initialized.
    bool shutdown, initialized;

    // The number of threads that are currently committed to possibly block
    // via outstanding jobs queued or being actively worked on. Used to limit
    // the number of iterations of parallel for loops that are invoked so as
    // to prevent deadlock due to oversubscription of threads.
    int threads_reserved;

    // The total min_threads of all top-level job groups that have been
    // enqueued and not yet completed. The pool keeps at least this many
    // threads, so that each group can get its min_threads even when some of
    // its jobs start after jobs of other groups have reserved threads.
    int threads_promised;

    // Number of non-blocking jobs submitted via halide_enqueue_cpu_work_async
    // that have not yet finished their completion callback.
    int async_jobs_in_flight;

    // For each thread, how many of the jobs it owns have stalled, indexed by
    // stalled_jobs_slot(). Only maintained for jobs that stall, because
    // finding the index can cost a syscall, and a stalled job has nothing
    // better to do.
    uint8_t stalled_jobs[MAX_THREADS];

    ALWAYS_INLINE bool running() const {
        return !shutdown;
    }

    // Used to check initial state is correct.
    ALWAYS_INLINE void assert_zeroed() const {
        // Assert that all fields except the mutex and desired threads count are zeroed.
        const char *bytes = ((const char *)&this->zero_marker);
        const char *limit = ((const char *)this) + sizeof(work_queue_t);
        while (bytes < limit && *bytes == 0) {
            bytes++;
        }
        halide_abort_if_false(nullptr, bytes == limit && "Logic error in thread pool work queue initialization.\n");
    }

    // Return the work queue to initial state. Must be called while locked
    // and queue will remain locked.
    ALWAYS_INLINE void reset() {
        // Ensure all fields except the mutex and desired hreads count are zeroed.
        char *bytes = ((char *)&this->zero_marker);
        char *limit = ((char *)this) + sizeof(work_queue_t);
        memset(bytes, 0, limit - bytes);
    }
};

WEAK work_queue_t work_queue = {};

#if EXTENDED_DEBUG

WEAK void print_job(work *job, const char *indent, const char *prefix = nullptr) {
    if (prefix == nullptr) {
        prefix = indent;
    }
    const char *name = job->task.name ? job->task.name : "<no name>";
    const char *parent_name = job->parent_job ? (job->parent_job->task.name ? job->parent_job->task.name : "<no name>") : "<no parent job>";
    log_message(prefix << name << "[" << job << "] serial: " << job->task.serial << " active_workers: " << job->active_workers << " min: " << job->task.min << " extent: " << job->task.extent << " siblings: " << job->siblings << " sibling count: " << job->sibling_count << " min_threads " << job->task.min_threads << " next_sempaphore: " << job->next_semaphore << " threads_reserved: " << job->threads_reserved << " parent_job: " << parent_name << "[" << job->parent_job << "]");
    for (int i = 0; i < job->task.num_semaphores; i++) {
        log_message(indent << "    semaphore " << (void *)job->task.semaphores[i].semaphore << " count " << job->task.semaphores[i].count << " val " << *(int *)job->task.semaphores[i].semaphore);
    }
}

WEAK void dump_job_state() {
    log_message("Dumping job state, jobs in queue:");
    work *job = work_queue.jobs;
    while (job != nullptr) {
        print_job(job, "    ");
        job = job->next_job;
    }
    log_message("Done dumping job state.");
}

#else

// clang-format off
#define print_job(job, indent, prefix)  do { /*nothing*/ } while (0)
#define dump_job_state()                do { /*nothing*/ } while (0)
// clang-format on

#endif

WEAK void worker_thread(void *);

WEAK void worker_thread_stall(work *owned_job) {
    work_queue.owners_sleeping++;
    owned_job->owner_is_sleeping = true;
    work_queue.wake_owners.wait(&work_queue.mutex);
    owned_job->owner_is_sleeping = false;
    work_queue.owners_sleeping--;
}

WEAK void worker_thread_idle() {
    work_queue.workers_sleeping++;
    if (work_queue.a_team_size > work_queue.target_a_team_size) {
        // Transition to B team
        work_queue.a_team_size--;
        work_queue.wake_b_team.wait(&work_queue.mutex);
        work_queue.a_team_size++;
    } else {
        work_queue.wake_a_team.wait(&work_queue.mutex);
    }
    work_queue.workers_sleeping--;
}

// A worker that found runnable work blocked only on an unavailable
// semaphore. Unlike an idle worker, it must be woken by a semaphore
// release, so it waits on its own channel rather than the A/B teams.
WEAK void worker_thread_blocked_on_semaphore() {
    work_queue.workers_sleeping++;
    work_queue.workers_parked_on_semaphore++;
    work_queue.wake_from_semaphore.wait(&work_queue.mutex);
    work_queue.workers_parked_on_semaphore--;
    work_queue.workers_sleeping--;
}

WEAK void worker_thread_already_locked(work *owned_job) {
    // Set the first time this job stalls. Threads that don't own a job are
    // free to work on anything, so they never need it.
    int slot = -1;

    while (owned_job ? owned_job->running() : !work_queue.shutdown) {
        work *job = work_queue.jobs;
        work **prev_ptr = &work_queue.jobs;

        // Did we pass over a job that we could otherwise run, but for an
        // unavailable semaphore? If so, a future semaphore release (not
        // just newly-enqueued work) can make us runnable.
        bool blocked_on_semaphore = false;

        if (owned_job) {
            if (owned_job->exit_status != halide_error_code_success) {
                if (owned_job->active_workers == 0) {
                    while (job != owned_job) {
                        prev_ptr = &job->next_job;
                        job = job->next_job;
                    }
                    *prev_ptr = job->next_job;
                    job->task.extent = 0;
                    continue;  // So loop exit is always in the same place.
                }
            } else {
                work *failed = owned_job->parent_job;
                while (failed && failed->exit_status == halide_error_code_success) {
                    failed = failed->parent_job;
                }
                if (failed) {
                    owned_job->exit_status = failed->exit_status;
                    // The wakeup can likely be only done under certain conditions, but it is only happening
                    // in when an error has already occurred and it seems more important to ensure reliable
                    // termination than to optimize this path.
                    work_queue.wake_owners.broadcast();
                    continue;
                }
            }
        }

        dump_job_state();

        // Find a job to run, preferring things near the top of the stack.
        while (job) {
            print_job(job, "", "Considering job ");
            // Only schedule tasks with enough free worker threads
            // around to complete. They may get stolen later, but only
            // by tasks which can themselves use them to complete
            // work, so forward progress is made.
            bool enough_threads;

            work *parent_job = job->parent_job;

            int threads_available;
            if (parent_job == nullptr) {
                // The + 1 is because work_queue.threads_created does not include the main thread.
                threads_available = (work_queue.threads_created + 1) - work_queue.threads_reserved;
            } else {
                if (parent_job->active_workers == 0) {
                    threads_available = parent_job->task.min_threads - parent_job->threads_reserved;
                } else {
                    threads_available = parent_job->active_workers * parent_job->task.min_threads - parent_job->threads_reserved;
                }
            }
            enough_threads = threads_available >= job->task.min_threads;

            if (!enough_threads) {
                log_message("Not enough threads for job " << job->task.name << " available: " << threads_available << " min_threads: " << job->task.min_threads);
                // Returning a reservation wakes workers parked on a semaphore.
                blocked_on_semaphore = true;
            }
            // Starting a job from another parallel region leaves the job we
            // own waiting on our stack, so only do it for jobs that can't
            // block, and only if we aren't already holding one that way.
            bool can_use_this_thread_stack =
                !owned_job || (job->siblings == owned_job->siblings);
            if (!can_use_this_thread_stack && job->task.min_threads == 0) {
                if (slot < 0) {
                    slot = stalled_jobs_slot();
                    work_queue.stalled_jobs[slot]++;
                }
                can_use_this_thread_stack =
                    work_queue.stalled_jobs[slot] < max_stalled_jobs;
            }
            if (!can_use_this_thread_stack) {
                log_message("Cannot run job " << job->task.name << " on this thread.");
            }
            bool can_add_worker = (!job->task.serial || (job->active_workers == 0));
            if (!can_add_worker) {
                log_message("Cannot add worker to job " << job->task.name);
            }

            if (enough_threads && can_use_this_thread_stack && can_add_worker) {
                if (job->make_runnable()) {
                    break;
                } else {
                    log_message("Cannot acquire semaphores for " << job->task.name);
                    blocked_on_semaphore = true;
                }
            }
            prev_ptr = &(job->next_job);
            job = job->next_job;
        }

        if (!job) {
            // There is no runnable job. Go to sleep.
            // The "stall" and "idle" function calls are not strictly necessary
            // and could be inlined here, but having symbols for these situations
            // is very informative when profiling.
            if (owned_job) {
                worker_thread_stall(owned_job);
            } else if (blocked_on_semaphore) {
                worker_thread_blocked_on_semaphore();
            } else {
                worker_thread_idle();
            }
            continue;
        }

        log_message("Working on job " << job->task.name);

        // Increment the active_worker count so that other threads
        // are aware that this job is still in progress even
        // though there are no outstanding tasks for it.
        job->active_workers++;

        if (job->parent_job == nullptr) {
            work_queue.threads_reserved += job->task.min_threads;
            log_message("Reserved " << job->task.min_threads << " on work queue for " << job->task.name << " giving " << work_queue.threads_reserved << " of " << work_queue.threads_created + 1);
        } else {
            job->parent_job->threads_reserved += job->task.min_threads;
            log_message("Reserved " << job->task.min_threads << " on " << job->parent_job->task.name << " for " << job->task.name << " giving " << job->parent_job->threads_reserved << " of " << job->parent_job->task.min_threads);
        }

        int result = halide_error_code_success;

        if (job->task.serial) {
            // Remove it from the stack while we work on it
            *prev_ptr = job->next_job;

            // Release the lock and do the task.
            halide_mutex_unlock(&work_queue.mutex);
            int total_iters = 0;
            int iters = 1;
            while (result == halide_error_code_success) {
                // Claim as many iterations as possible
                while ((job->task.extent - total_iters) > iters &&
                       job->make_runnable()) {
                    iters++;
                }
                if (iters == 0) {
                    break;
                }

                // Do them
                result = halide_do_loop_task(job->user_context, job->task.fn,
                                             job->task.min + total_iters, iters,
                                             job->task.closure, job);
                total_iters += iters;
                iters = 0;
            }
            halide_mutex_lock(&work_queue.mutex);

            job->task.min += total_iters;
            job->task.extent -= total_iters;

            // Put it back on the job stack, if it hasn't failed.
            if (result != halide_error_code_success) {
                job->task.extent = 0;  // Force job to be finished.
            } else if (job->task.extent > 0) {
                job->next_job = work_queue.jobs;
                work_queue.jobs = job;
            }
        } else {
            // Claim a task from it.
            work myjob = *job;
            job->task.min++;
            job->task.extent--;

            // If there were no more tasks pending for this job, remove it
            // from the stack.
            if (job->task.extent == 0) {
                *prev_ptr = job->next_job;
            }

            // Release the lock and do the task.
            halide_mutex_unlock(&work_queue.mutex);
            if (myjob.task_fn) {
                result = halide_do_task(myjob.user_context, myjob.task_fn,
                                        myjob.task.min, myjob.task.closure);
            } else {
                result = halide_do_loop_task(myjob.user_context, myjob.task.fn,
                                             myjob.task.min, 1,
                                             myjob.task.closure, job);
            }
            halide_mutex_lock(&work_queue.mutex);
        }

        if (result != halide_error_code_success) {
            log_message("Saw thread pool saw error from task: " << (int)result);
        }

        bool wake_owners = false;

        // If this task failed, set the exit status on the job, and wake the
        // owners, as jobs nested arbitrarily deep within it must now fail too.
        if (result != halide_error_code_success) {
            if (job->exit_status == halide_error_code_success) {
                job->exit_status = result;
            }
            wake_owners = true;
            // Mark all siblings as also failed.
            for (int i = 0; i < job->sibling_count; i++) {
                log_message("Marking " << job->sibling_count << " siblings ");
                if (job->siblings[i].exit_status == halide_error_code_success) {
                    job->siblings[i].exit_status = result;
                }
                log_message("Done marking siblings.");
            }
            // Non-blocking async jobs have no sleeping owner thread to unlink
            // them on failure, so remove any remaining iterations from the
            // queue immediately.
            if (job->complete_async_fn != nullptr && job->task.extent > 0) {
                work **unlink_ptr = &work_queue.jobs;
                while (*unlink_ptr != nullptr && *unlink_ptr != job) {
                    unlink_ptr = &((*unlink_ptr)->next_job);
                }
                if (*unlink_ptr == job) {
                    *unlink_ptr = job->next_job;
                }
                job->task.extent = 0;
            }
        }

        if (job->parent_job == nullptr) {
            work_queue.threads_reserved -= job->task.min_threads;
            log_message("Returned " << job->task.min_threads << " to work queue for " << job->task.name << " giving " << work_queue.threads_reserved << " of " << work_queue.threads_created + 1);
        } else {
            job->parent_job->threads_reserved -= job->task.min_threads;
            log_message("Returned " << job->task.min_threads << " to " << job->parent_job->task.name << " for " << job->task.name << " giving " << job->parent_job->threads_reserved << " of " << job->parent_job->task.min_threads);
        }

        // Threads that couldn't start a job for lack of reserved threads
        // may be able to now.
        if (job->task.min_threads) {
            if (work_queue.workers_parked_on_semaphore) {
                work_queue.wake_from_semaphore.broadcast();
            }
            wake_owners = wake_owners || work_queue.owners_sleeping;
        }

        // We are no longer active on this job
        job->active_workers--;

        log_message("Done working on job " << job->task.name);

        const bool async_job_finished =
            (job->complete_async_fn != nullptr) &&
            (job->active_workers == 0) &&
            (job->task.extent == 0 || job->exit_status != halide_error_code_success);

        halide_complete_cpu_work_async_t async_fn = nullptr;
        void *async_ctx = nullptr;
        int async_status = halide_error_code_success;
        if (async_job_finished) {
            async_fn = job->complete_async_fn;
            async_ctx = job->complete_async_ctx;
            async_status = job->exit_status;
            job->complete_async_fn = nullptr;
            job->complete_async_ctx = nullptr;
            work_queue.threads_promised -= job->promised_threads;
            job->promised_threads = 0;
        }

        // A serial job is put back unfinished when its semaphores run dry.
        // A release that lands while we still hold it wakes the owners, but
        // they can't add themselves to the job then, so they go back to
        // sleep. (The job's owner may be sleeping on a sibling job, so
        // job->owner_is_sleeping isn't enough to tell.) If our own job is
        // done, we won't look at this one again, so wake the owners now.
        if (wake_owners ||
            (!async_job_finished && job->active_workers == 0 && (job->task.extent == 0 || job->exit_status != halide_error_code_success) && job->owner_is_sleeping) ||
            (!async_job_finished && job->task.serial && job->task.extent > 0 && work_queue.owners_sleeping)) {
            // The job is done, was put back, or some owned job failed via sibling linkage. Wake up the owner.
            work_queue.wake_owners.broadcast();
        }

        if (async_job_finished) {
            // Run the completion hook outside work_queue.mutex: it may free
            // `job` and enqueue dependent async jobs (which increment
            // async_jobs_in_flight before we decrement ours below).
            halide_mutex_unlock(&work_queue.mutex);
            async_fn(async_ctx, async_status);
            halide_mutex_lock(&work_queue.mutex);
            work_queue.async_jobs_in_flight--;
            if (work_queue.async_jobs_in_flight == 0 && work_queue.owners_sleeping) {
                work_queue.wake_owners.broadcast();
            }
        }
    }

    if (slot >= 0) {
        work_queue.stalled_jobs[slot]--;
    }
}

WEAK void worker_thread(void *arg) {
    halide_mutex_lock(&work_queue.mutex);
    worker_thread_already_locked((work *)arg);
    halide_mutex_unlock(&work_queue.mutex);
}

// Returns the number of threads promised to the jobs, which the caller must
// subtract from work_queue.threads_promised once they complete.
WEAK int enqueue_work_already_locked(int num_jobs, work *jobs, work *task_parent, bool caller_assists = true) {
    if (!work_queue.initialized) {
        work_queue.assert_zeroed();

        // Compute the desired number of threads to use. Other code
        // can also mess with this value, but only when the work queue
        // is locked.
        if (!work_queue.desired_threads_working) {
            work_queue.desired_threads_working = default_desired_num_threads();
        }
        work_queue.desired_threads_working = clamp_num_threads(work_queue.desired_threads_working);
        work_queue.initialized = true;
    }

    // Gather some information about the work.

    // Some tasks require a minimum number of threads to make forward
    // progress. Also assume the blocking tasks need to run concurrently.
    int min_threads = 0;

    // Count how many workers to wake. Start at -1 when the calling thread
    // will immediately enter worker_thread_already_locked, or 0 for
    // non-blocking async submissions where the caller returns immediately.
    int workers_to_wake = caller_assists ? -1 : 0;

    // Could stalled owners of other tasks conceivably help with one
    // of these jobs.
    bool stealable_jobs = false;

    bool job_has_acquires = false;
    bool job_may_block = false;
    for (int i = 0; i < num_jobs; i++) {
        if (jobs[i].task.min_threads == 0) {
            stealable_jobs = true;
        } else {
            job_may_block = true;
            min_threads += jobs[i].task.min_threads;
        }
        if (jobs[i].task.num_semaphores != 0) {
            job_has_acquires = true;
        }

        if (jobs[i].task.serial) {
            workers_to_wake++;
        } else {
            workers_to_wake += jobs[i].task.extent;
        }
    }

    if (task_parent == nullptr) {
        // This is here because some top-level jobs may block, but are not accounted for
        // in any enclosing min_threads count. In order to handle extern stages and such
        // correctly, we likely need to make the total min_threads for an invocation of
        // a pipeline a property of the entire thing. This approach works because we use
        // the increased min_threads count to increase the size of the thread pool. It should
        // even be safe against reservation races because this is happening under the work
        // queue lock and that lock will be held into running the job. However that's many
        // lines of code from here to there and it is not guaranteed this will be the first
        // job run.
        if (job_has_acquires || job_may_block) {
            log_message("enqueue_work_already_locked adding one to min_threads.");
            min_threads += 1;
        }
        work_queue.threads_promised += min_threads;

        // Spawn more threads if necessary. When !caller_assists, the calling
        // thread returns immediately rather than joining as a worker, so we
        // need up to desired_threads_working background threads (including at
        // least 1 thread when HL_NUM_THREADS=1).
        const int target_pool_threads = caller_assists ?
                                            (work_queue.desired_threads_working - 1) :
                                            work_queue.desired_threads_working;
        const int extra_caller_thread = caller_assists ? 1 : 0;
        while (work_queue.threads_created < MAX_THREADS &&
               ((work_queue.threads_created < target_pool_threads) ||
                (work_queue.threads_created + extra_caller_thread) - work_queue.threads_reserved < min_threads ||
                work_queue.threads_created + extra_caller_thread < work_queue.threads_promised)) {
            // We might need to make some new threads, if work_queue.desired_threads_working has
            // increased, or if there aren't enough threads to complete this new task.
            work_queue.a_team_size++;
            work_queue.threads[work_queue.threads_created++] =
                halide_spawn_thread(worker_thread, nullptr);
        }
        log_message("enqueue_work_already_locked top level job " << jobs[0].task.name << " with min_threads " << min_threads << " work_queue.threads_created " << work_queue.threads_created << " work_queue.threads_reserved " << work_queue.threads_reserved);
        if (job_has_acquires || job_may_block) {
            work_queue.threads_reserved++;
        }
    } else {
        log_message("enqueue_work_already_locked job " << jobs[0].task.name << " with min_threads " << min_threads << " task_parent " << task_parent->task.name << " task_parent->task.min_threads " << task_parent->task.min_threads << " task_parent->threads_reserved " << task_parent->threads_reserved);
        if (job_has_acquires || job_may_block) {
            task_parent->threads_reserved++;
        }
    }

    // Push the jobs onto the stack.
    for (int i = num_jobs - 1; i >= 0; i--) {
        // We could bubble it downwards based on some heuristics, but
        // it's not strictly necessary to do so.
        jobs[i].next_job = work_queue.jobs;
        jobs[i].siblings = &jobs[0];
        jobs[i].sibling_count = num_jobs;
        jobs[i].threads_reserved = 0;
        work_queue.jobs = jobs + i;
    }

    bool nested_parallelism =
        work_queue.owners_sleeping ||
        (work_queue.workers_sleeping < work_queue.threads_created);

    // Wake up an appropriate number of threads
    if (nested_parallelism || workers_to_wake > work_queue.workers_sleeping) {
        // If there's nested parallelism going on, we just wake up
        // everyone. TODO: make this more precise.
        work_queue.target_a_team_size = work_queue.threads_created;
    } else {
        work_queue.target_a_team_size = workers_to_wake;
    }

    work_queue.wake_a_team.broadcast();
    if (work_queue.target_a_team_size > work_queue.a_team_size) {
        work_queue.wake_b_team.broadcast();
        if (stealable_jobs) {
            work_queue.wake_owners.broadcast();
        }
    }

    // Workers blocked on a semaphore wait on their own channel, so the
    // broadcasts above don't reach them. Wake them too: they may be able
    // to steal this newly-enqueued work.
    if (work_queue.workers_parked_on_semaphore) {
        work_queue.wake_from_semaphore.broadcast();
    }

    if (job_has_acquires || job_may_block) {
        if (task_parent != nullptr) {
            task_parent->threads_reserved--;
        } else {
            work_queue.threads_reserved--;
        }
    }

    return task_parent == nullptr ? min_threads : 0;
}

WEAK halide_do_task_t custom_do_task = halide_default_do_task;
WEAK halide_do_loop_task_t custom_do_loop_task = halide_default_do_loop_task;
WEAK halide_do_par_for_t custom_do_par_for = halide_default_do_par_for;
WEAK halide_do_parallel_tasks_t custom_do_parallel_tasks = halide_default_do_parallel_tasks;
WEAK halide_semaphore_init_t custom_semaphore_init = halide_default_semaphore_init;
WEAK halide_semaphore_try_acquire_t custom_semaphore_try_acquire = halide_default_semaphore_try_acquire;
WEAK halide_semaphore_release_t custom_semaphore_release = halide_default_semaphore_release;

}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

using namespace Halide::Runtime::Internal;

extern "C" {

namespace {
WEAK __attribute__((destructor)) void halide_thread_pool_cleanup() {
    halide_shutdown_thread_pool();
}
}  // namespace

WEAK int halide_default_do_task(void *user_context, halide_task_t f, int idx,
                                uint8_t *closure) {
    return f(user_context, idx, closure);
}

WEAK int halide_default_do_loop_task(void *user_context, halide_loop_task_t f,
                                     int min, int extent, uint8_t *closure,
                                     void *task_parent) {
    return f(user_context, min, extent, closure, task_parent);
}

WEAK int halide_default_do_par_for(void *user_context, halide_task_t f,
                                   int min, int size, uint8_t *closure) {
    if (size <= 0) {
        return halide_error_code_success;
    }

    work job;
    job.task.fn = nullptr;
    job.task.min = min;
    job.task.extent = size;
    job.task.serial = false;
    job.task.semaphores = nullptr;
    job.task.num_semaphores = 0;
    job.task.closure = closure;
    job.task.min_threads = 0;
    job.task.name = nullptr;
    job.task_fn = f;
    job.user_context = user_context;
    job.exit_status = halide_error_code_success;
    job.active_workers = 0;
    job.next_semaphore = 0;
    job.owner_is_sleeping = false;
    job.complete_async_fn = nullptr;
    job.complete_async_ctx = nullptr;
    job.promised_threads = 0;
    job.siblings = &job;  // guarantees no other job points to the same siblings.
    job.sibling_count = 0;
    job.parent_job = nullptr;
    halide_mutex_lock(&work_queue.mutex);
    int promised = enqueue_work_already_locked(1, &job, nullptr);
    worker_thread_already_locked(&job);
    work_queue.threads_promised -= promised;
    halide_mutex_unlock(&work_queue.mutex);
    return job.exit_status;
}

WEAK int halide_enqueue_cpu_work_async(void *user_context, work *job) {
    if (job->task.extent <= 0) {
        halide_complete_cpu_work_async_t fn = job->complete_async_fn;
        void *ctx = job->complete_async_ctx;
        job->complete_async_fn = nullptr;
        job->complete_async_ctx = nullptr;
        if (fn != nullptr) {
            fn(ctx, halide_error_code_success);
        }
        return halide_error_code_success;
    }

    job->user_context = user_context;
    job->exit_status = halide_error_code_success;
    job->active_workers = 0;
    job->next_semaphore = 0;
    job->owner_is_sleeping = false;
    job->siblings = job;
    job->sibling_count = 0;
    job->parent_job = nullptr;
    job->promised_threads = 0;

    halide_mutex_lock(&work_queue.mutex);
    job->promised_threads = enqueue_work_already_locked(1, job, nullptr, /*caller_assists=*/false);
    work_queue.async_jobs_in_flight++;
    halide_mutex_unlock(&work_queue.mutex);
    return halide_error_code_success;
}

WEAK int halide_default_do_parallel_tasks(void *user_context, int num_tasks,
                                          struct halide_parallel_task_t *tasks,
                                          void *task_parent) {
    work *jobs = (work *)__builtin_alloca(sizeof(work) * num_tasks);

    int num_jobs = 0;
    for (int i = 0; i < num_tasks; i++) {
        if (tasks[i].extent <= 0) {
            continue;
        }
        work &job = jobs[num_jobs++];
        job.task = tasks[i];
        job.task_fn = nullptr;
        job.user_context = user_context;
        job.exit_status = halide_error_code_success;
        job.active_workers = 0;
        job.next_semaphore = 0;
        job.owner_is_sleeping = false;
        job.complete_async_fn = nullptr;
        job.complete_async_ctx = nullptr;
        job.promised_threads = 0;
        job.parent_job = (work *)task_parent;
    }
    num_tasks = num_jobs;

    if (num_tasks == 0) {
        return halide_error_code_success;
    }

    halide_mutex_lock(&work_queue.mutex);
    int promised = enqueue_work_already_locked(num_tasks, jobs, (work *)task_parent);
    int exit_status = halide_error_code_success;
    for (int i = 0; i < num_tasks; i++) {
        // It doesn't matter what order we join the tasks in, because
        // we'll happily assist with siblings too.
        worker_thread_already_locked(jobs + i);
        if (jobs[i].exit_status != halide_error_code_success) {
            exit_status = jobs[i].exit_status;
        }
    }
    work_queue.threads_promised -= promised;
    halide_mutex_unlock(&work_queue.mutex);
    return exit_status;
}

WEAK int halide_set_num_threads(int n) {
    if (n < 0) {
        halide_error(nullptr, "halide_set_num_threads: must be >= 0.");
    }
    // Don't make this an atomic swap - we don't want to be changing
    // the desired number of threads while another thread is in the
    // middle of a sequence of non-atomic operations.
    halide_mutex_lock(&work_queue.mutex);
    if (n == 0) {
        n = default_desired_num_threads();
    }
    int old = work_queue.desired_threads_working;
    work_queue.desired_threads_working = clamp_num_threads(n);
    halide_mutex_unlock(&work_queue.mutex);
    return old;
}

WEAK int halide_get_num_threads() {
    halide_mutex_lock(&work_queue.mutex);
    int n = work_queue.desired_threads_working;
    halide_mutex_unlock(&work_queue.mutex);
    return n;
}

WEAK int halide_thread_pool_keep_awake(bool keep_awake) {
    if (keep_awake) {
        // Idle threads that are already asleep start spinning once the next
        // parallel loop wakes them.
        return Synchronization::atomic_add_fetch_sequentially_consistent(&keep_awake_count, 1);
    }

    // Threads spinning because of the count notice it dropping to zero on
    // their next poll and go to sleep, so there's nothing to wake here.
    int count;
    Synchronization::atomic_load_relaxed(&keep_awake_count, &count);
    int desired;
    do {
        if (count <= 0) {
            halide_error(nullptr, "halide_thread_pool_keep_awake(false) called without a matching halide_thread_pool_keep_awake(true).\n");
            return halide_error_code_generic_error;
        }
        desired = count - 1;
    } while (!Synchronization::atomic_cas_weak_relacq_relaxed(&keep_awake_count, &count, &desired));
    return desired;
}

WEAK void halide_shutdown_thread_pool() {
    if (work_queue.initialized) {
        // Wake everyone up and tell them the party's over and it's time
        // to go home. This includes threads spinning because the
        // keep-awake count is held. The count itself is preserved, so the
        // threads of a restarted pool stay awake too.
        // Drain any in-flight non-blocking async CPU jobs before shutting down
        // worker threads so all timelines complete and heap nodes are freed.
        halide_mutex_lock(&work_queue.mutex);
        while (work_queue.async_jobs_in_flight > 0) {
            work_queue.owners_sleeping++;
            work_queue.wake_owners.wait(&work_queue.mutex);
            work_queue.owners_sleeping--;
        }

        work_queue.shutdown = true;
        work_queue.wake_owners.broadcast();
        work_queue.wake_a_team.broadcast();
        work_queue.wake_b_team.broadcast();
        work_queue.wake_from_semaphore.broadcast();
        halide_mutex_unlock(&work_queue.mutex);

        // Wait until they leave
        for (int i = 0; i < work_queue.threads_created; i++) {
            halide_join_thread(work_queue.threads[i]);
        }

        // Tidy up
        work_queue.reset();
    }
}

struct halide_semaphore_impl_t {
    int value;
};

WEAK int halide_default_semaphore_init(halide_semaphore_t *s, int n) {
    halide_semaphore_impl_t *sem = (halide_semaphore_impl_t *)s;
    Halide::Runtime::Internal::Synchronization::atomic_store_release(&sem->value, &n);
    return n;
}

WEAK int halide_default_semaphore_release(halide_semaphore_t *s, int n) {
    halide_semaphore_impl_t *sem = (halide_semaphore_impl_t *)s;
    int old_val = Halide::Runtime::Internal::Synchronization::atomic_fetch_add_acquire_release(&sem->value, n);
    if (n != 0) {
        halide_mutex_lock(&work_queue.mutex);
        if (work_queue.workers_parked_on_semaphore) {
            work_queue.wake_from_semaphore.broadcast();
        }
        if (work_queue.owners_sleeping) {
            work_queue.wake_owners.broadcast();
        }
        halide_mutex_unlock(&work_queue.mutex);
    }
    return old_val + n;
}

WEAK bool halide_default_semaphore_try_acquire(halide_semaphore_t *s, int n) {
    if (n == 0) {
        return true;
    }
    halide_semaphore_impl_t *sem = (halide_semaphore_impl_t *)s;
    // Decrement and get new value
    int expected;
    int desired;
    Halide::Runtime::Internal::Synchronization::atomic_load_acquire(&sem->value, &expected);
    do {
        desired = expected - n;
    } while (desired >= 0 &&
             !Halide::Runtime::Internal::Synchronization::atomic_cas_weak_relacq_relaxed(&sem->value, &expected, &desired));
    return desired >= 0;
}

WEAK halide_do_task_t halide_set_custom_do_task(halide_do_task_t f) {
    halide_do_task_t result = custom_do_task;
    custom_do_task = f;
    return result;
}

WEAK halide_do_loop_task_t halide_set_custom_do_loop_task(halide_do_loop_task_t f) {
    halide_do_loop_task_t result = custom_do_loop_task;
    custom_do_loop_task = f;
    return result;
}

WEAK halide_do_par_for_t halide_set_custom_do_par_for(halide_do_par_for_t f) {
    halide_do_par_for_t result = custom_do_par_for;
    custom_do_par_for = f;
    return result;
}

WEAK void halide_set_custom_parallel_runtime(
    halide_do_par_for_t do_par_for,
    halide_do_task_t do_task,
    halide_do_loop_task_t do_loop_task,
    halide_do_parallel_tasks_t do_parallel_tasks,
    halide_semaphore_init_t semaphore_init,
    halide_semaphore_try_acquire_t semaphore_try_acquire,
    halide_semaphore_release_t semaphore_release) {

    custom_do_par_for = do_par_for;
    custom_do_task = do_task;
    custom_do_loop_task = do_loop_task;
    custom_do_parallel_tasks = do_parallel_tasks;
    custom_semaphore_init = semaphore_init;
    custom_semaphore_try_acquire = semaphore_try_acquire;
    custom_semaphore_release = semaphore_release;
}

WEAK int halide_do_task(void *user_context, halide_task_t f, int idx,
                        uint8_t *closure) {
    return (*custom_do_task)(user_context, f, idx, closure);
}

WEAK int halide_do_par_for(void *user_context, halide_task_t f,
                           int min, int size, uint8_t *closure) {
    return (*custom_do_par_for)(user_context, f, min, size, closure);
}

WEAK int halide_do_loop_task(void *user_context, halide_loop_task_t f,
                             int min, int size, uint8_t *closure, void *task_parent) {
    return custom_do_loop_task(user_context, f, min, size, closure, task_parent);
}

WEAK int halide_do_parallel_tasks(void *user_context, int num_tasks,
                                  struct halide_parallel_task_t *tasks,
                                  void *task_parent) {
    return custom_do_parallel_tasks(user_context, num_tasks, tasks, task_parent);
}

WEAK int halide_semaphore_init(struct halide_semaphore_t *sema, int count) {
    return custom_semaphore_init(sema, count);
}

WEAK int halide_semaphore_release(struct halide_semaphore_t *sema, int count) {
    return custom_semaphore_release(sema, count);
}

WEAK bool halide_semaphore_try_acquire(struct halide_semaphore_t *sema, int count) {
    return custom_semaphore_try_acquire(sema, count);
}
}
