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

// A condition variable, augmented with a bit of spinning on an atomic counter
// before going to sleep for real.
struct halide_cond_with_spinning {
    halide_cond cond;
    uintptr_t counter;

    void wait(halide_mutex *mutex, bool spin = true, bool keep_awake = true) {
        if (!spin) {
            halide_cond_wait(&cond, mutex);
            return;
        }
        uintptr_t initial;
        Synchronization::atomic_load_relaxed(&counter, &initial);
        auto bumped = [&]() {
            uintptr_t current;
            Synchronization::atomic_load_relaxed(&counter, &current);
            return current != initial;
        };
        halide_mutex_unlock(mutex);
        bool woken = Synchronization::spin_until(bumped, keep_awake);
        halide_mutex_lock(mutex);
        // The counter is only ever incremented with the lock held, so checking
        // it again here means we can't miss a broadcast.
        if (!woken && !bumped()) {
            halide_cond_wait(&cond, mutex);
        }
    }

    void broadcast() {
        // Release any spinning waiters
        Synchronization::atomic_fetch_add_acquire_release(&counter, (uintptr_t)1);

        // Release any sleeping waiters
        halide_cond_broadcast(&cond);
    }
};

// The number of enqueued jobs with unclaimed tasks. Changed atomically, by
// whichever thread claims or abandons a job's last task, so that a worker that
// finishes a job can check for more work without the lock.
WEAK int jobs_with_unclaimed_tasks = 0;

// Jobs with at most this many tasks track which ones are unclaimed, so that
// threads can claim particular ones.
constexpr int max_bitmask_tasks = sizeof(uintptr_t) * 8;

ALWAYS_INLINE void work::init(void *uc, work *parent,
                              halide_complete_cpu_work_async_t async_fn,
                              void *async_ctx) {
    user_context = uc;
    parent_job = parent;
    exit_status = halide_error_code_success;
    active_workers = 0;
    next_semaphore = 0;
    complete_async_fn = async_fn;
    complete_async_ctx = async_ctx;
    promised_threads = 0;
    if (task.extent <= max_bitmask_tasks && !task.serial) {
        unclaimed_tasks = ~(uintptr_t)0 >> (max_bitmask_tasks - task.extent);
        claimed = task.extent;
    } else {
        unclaimed_tasks = 0;
        claimed = 0;
    }
}

// Simple jobs can be worked on without the lock.
ALWAYS_INLINE bool work::simple() const {
    return task.min_threads == 0 && task.num_semaphores == 0 && !task.serial;
}

ALWAYS_INLINE bool work::make_runnable() {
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

ALWAYS_INLINE bool work::has_unclaimed_tasks() {
    uintptr_t mask;
    int c;
    Synchronization::atomic_load_acquire(&unclaimed_tasks, &mask);
    Synchronization::atomic_load_acquire(&claimed, &c);
    return mask || c < task.extent;
}

// A thread claims a task only while holding a reference, so checking for
// unclaimed tasks first means we can't miss a thread that is running one.
ALWAYS_INLINE bool work::running() {
    if (has_unclaimed_tasks()) {
        return true;
    }
    int active;
    Synchronization::atomic_load_acquire(&active_workers, &active);
    return active != 0;
}

// Claim one of the tasks, returning its offset from task.min, or -1 if
// there are none left. Prefers the task at offset preferred, then the ones
// sharing the most leading bits with it, as those tend to be computed by
// threads that share a cache with this one.
ALWAYS_INLINE int work::claim_task(int preferred) {
    uintptr_t mask;
    Synchronization::atomic_load_relaxed(&unclaimed_tasks, &mask);
    while (mask) {
        uintptr_t nearby = (uintptr_t)1 << preferred;
        for (int t = 1; !(mask & nearby); t *= 2) {
            nearby |= (preferred & t) ? (nearby >> t) : (nearby << t);
        }
        uintptr_t candidates = mask & nearby;
        uintptr_t bit = candidates & -candidates;
        mask = Synchronization::atomic_fetch_and_sequentially_consistent(&unclaimed_tasks, ~bit);
        if (mask & bit) {
            if (mask == bit) {
                claimed_last_task();
            }
            return __builtin_ctzll((uint64_t)bit);
        }
    }
    int c;
    Synchronization::atomic_load_relaxed(&claimed, &c);
    if (c >= task.extent) {
        return -1;
    }
    c = Synchronization::atomic_fetch_add_sequentially_consistent(&claimed, 1);
    if (c == task.extent - 1) {
        claimed_last_task();
    }
    return c < task.extent ? c : -1;
}

// Claim the tasks before offset end. Must be called with the lock held.
ALWAYS_INLINE void work::claim_serial_tasks(int end) {
    if (claimed < task.extent) {
        Synchronization::atomic_store_release(&claimed, &end);
        if (end == task.extent) {
            claimed_last_task();
        }
    }
}

ALWAYS_INLINE void work::claimed_last_task() {
    Synchronization::atomic_fetch_sub_sequentially_consistent(&jobs_with_unclaimed_tasks, 1);
}

// Mark the job as failed and abandon its unclaimed tasks. Must be called
// with the lock held.
ALWAYS_INLINE void work::fail(int result) {
    if (exit_status == halide_error_code_success) {
        exit_status = result;
    }
    if (Synchronization::atomic_fetch_and_sequentially_consistent(&unclaimed_tasks, (uintptr_t)0) ||
        Synchronization::atomic_exchange_acquire(&claimed, task.extent) < task.extent) {
        claimed_last_task();
    }
}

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
    return max(1, min(threads, MAX_THREADS));
}

// A worker thread. Worker i is thread number i + 1, after the thread that owns
// the job. Aligned so that handing work to one worker doesn't disturb another.
struct alignas(128) worker_t {
    halide_thread *thread;

    // Set by whoever wakes an idle worker: a simple job the waker took a
    // reference to and claimed a task of on the worker's behalf, or
    // look_for_work. An idle worker that stops spinning sets it to asleep()
    // and sleeps on its address.
    work *handoff;
    int handoff_task;

    // Whether the worker is waiting for a handoff. The worker sets it, and
    // whoever wakes it clears it with a compare-and-swap, both sometimes
    // without the lock.
    bool idle;
};

// A handoff telling a worker to look for work in the job stack.
ALWAYS_INLINE work *look_for_work() {
    return (work *)(uintptr_t)1;
}

// The handoff of a worker sleeping until it gets a real one.
ALWAYS_INLINE work *asleep() {
    return (work *)(uintptr_t)2;
}

// The work queue and thread pool is weak, so one big work queue is shared by all halide functions
struct work_queue_t {
    // Fields are protected by this mutex, except where noted.
    halide_mutex mutex;

    // The desired number threads doing work (HL_NUM_THREADS).
    int desired_threads_working;

    // All fields after this must be zero in the initial state. See assert_zeroed
    // Field serves both to mark the offset in struct and as layout padding.
    int zero_marker;

    // Singly linked list for job stack
    work *jobs;

    // The number threads created. Read atomically without the lock.
    int threads_created;

    // The number of workers allowed to take work (workers 1 .. workers_active).
    // Bounded by desired_threads_working - 1 unless more are needed for
    // threads_promised or min_threads, and raised to threads_created on
    // shutdown. The rest park on wake_excess the next time they take the lock.
    // Read atomically without the lock.
    int workers_active;

    // How many more idle workers should be woken while there are unclaimed
    // tasks. Changed atomically without the lock.
    int wakes_owed;

    // Owners waiting for their job to finish sleep on this. Any code that
    // may invalidate any of the reasons an owner may have slept must
    // broadcast it.
    halide_cond_with_spinning wake_owners;

    // Workers that found a job they could run but for an unavailable
    // semaphore or too few unreserved threads sleep on this instead, so that
    // semaphore releases and returned reservations wake only the threads that
    // care.
    halide_cond_with_spinning wake_blocked;

    // Workers numbered above workers_active sleep on this.
    halide_cond_with_spinning wake_excess;

    // The number of sleeping owners. An over-estimate - a waking-up thread may
    // not have decremented this yet. Changed atomically, so that a thread
    // dropping the last reference to a simple job can check it without the
    // lock.
    int owners_sleeping;

    // The number of workers sleeping on wake_blocked.
    int workers_blocked;

    // Global flags indicating the threadpool should shut down, and
    // whether the thread pool has been initialized. shutdown is read
    // atomically without the lock.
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

    worker_t workers[MAX_THREADS];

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

WEAK void wake_worker(int i) {
    Synchronization::wake_address((uintptr_t *)&work_queue.workers[i].handoff);
}

// Claim an idle worker, so that we can give it a handoff.
ALWAYS_INLINE bool claim_worker(worker_t *w) {
    bool idle = true, busy = false;
    return Synchronization::atomic_cas_strong_sequentially_consistent(&w->idle, &idle, &busy);
}

// Give a claimed worker its handoff, waking it if it's asleep.
ALWAYS_INLINE void hand_off(int i, work *job, int task) {
    worker_t *w = &work_queue.workers[i];
    w->handoff_task = task;
    if (Synchronization::atomic_exchange_acq_rel(&w->handoff, job) == asleep()) {
        wake_worker(i);
    }
}

// While there are unclaimed tasks and wakes owed, wake up to two idle workers
// to look for work, starting the search for each at the given worker. Each
// worker woken this way does the same before looking for work, starting at
// 2i + 2 for worker i, so that waking many doesn't serialize on one thread,
// and workers woken after the work is all claimed wake no more. oneTBB and
// LLVM's OpenMP runtime also wake their workers in a tree.
WEAK void wake_owed_workers(int start) {
    for (int c = 0; c < 2; c++) {
        int pending;
        bool shutdown;
        Synchronization::atomic_load_relaxed(&jobs_with_unclaimed_tasks, &pending);
        Synchronization::atomic_load_relaxed(&work_queue.shutdown, &shutdown);
        if (!pending && !shutdown) {
            return;
        }
        int owed;
        Synchronization::atomic_load_relaxed(&work_queue.wakes_owed, &owed);
        do {
            if (owed <= 0) {
                return;
            }
            int fewer = owed - 1;
            if (Synchronization::atomic_cas_weak_relacq_relaxed(&work_queue.wakes_owed, &owed, &fewer)) {
                break;
            }
        } while (true);
        // Load after taking the token so we see every worker that existed
        // when the wake was owed (including on shutdown).
        int n;
        Synchronization::atomic_load_acquire(&work_queue.threads_created, &n);
        int t = 0;
        for (; t < n; t++) {
            int i = (start + c + t) % n;
            worker_t *w = &work_queue.workers[i];
            bool idle;
            Synchronization::atomic_load_relaxed(&w->idle, &idle);
            if (idle && claim_worker(w)) {
                hand_off(i, look_for_work(), -1);
                break;
            }
        }
        if (t == n) {
            // No one is idle.
            return;
        }
    }
}

// The count that the min_threads of a job with the given parent are reserved
// from.
ALWAYS_INLINE int &threads_reserved_in(work *parent) {
    return parent ? parent->threads_reserved : work_queue.threads_reserved;
}

// Recompute work_queue.workers_active. Must be called with work_queue.mutex held.
ALWAYS_INLINE void update_workers_active_already_locked(int extra_min_threads = 0) {
    const int caller_threads = work_queue.async_jobs_in_flight > 0 ? 0 : 1;
    int needed = work_queue.desired_threads_working - caller_threads;
    if (work_queue.threads_promised - caller_threads > needed) {
        needed = work_queue.threads_promised - caller_threads;
    }
    if (work_queue.threads_reserved + extra_min_threads - caller_threads > needed) {
        needed = work_queue.threads_reserved + extra_min_threads - caller_threads;
    }
    int active = max(0, min(needed, work_queue.threads_created));
    bool grew = active > work_queue.workers_active;
    Synchronization::atomic_store_release(&work_queue.workers_active, &active);
    if (grew) {
        work_queue.wake_excess.broadcast();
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

#if EXTENDED_DEBUG

WEAK void print_job(work *job, const char *indent, const char *prefix = nullptr) {
    if (prefix == nullptr) {
        prefix = indent;
    }
    const char *name = job->task.name ? job->task.name : "<no name>";
    const char *parent_name = job->parent_job ? (job->parent_job->task.name ? job->parent_job->task.name : "<no name>") : "<no parent job>";
    log_message(prefix << name << "[" << job << "] serial: " << job->task.serial << " active_workers: " << job->active_workers << " min: " << job->task.min << " extent: " << job->task.extent << " claimed: " << job->claimed << " unclaimed: " << (uint64_t)job->unclaimed_tasks << " siblings: " << job->siblings << " sibling count: " << job->sibling_count << " min_threads " << job->task.min_threads << " next_sempaphore: " << job->next_semaphore << " threads_reserved: " << job->threads_reserved << " parent_job: " << parent_name << "[" << job->parent_job << "]");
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

// The task a thread should claim first. Thread 0 is whichever thread owns the
// job, and thread i > 0 is worker i - 1. If there are at least as many threads
// as tasks, thread i prefers task i. Otherwise each thread prefers the start
// of its own contiguous block of tasks.
ALWAYS_INLINE int preferred_task(const work *job, int me) {
    int tasks = job->task.extent;
    if (tasks > max_bitmask_tasks) {
        return 0;
    }
    int threads;
    Synchronization::atomic_load_acquire(&work_queue.workers_active, &threads);
    threads++;
    int m = me % threads;
    return tasks <= threads ? m % tasks : (m * tasks) / threads;
}

// Must be called with the lock held.
WEAK void record_failure(work *job, int result) {
    log_message("Saw thread pool saw error from task: " << (int)result);
    job->fail(result);
    for (int i = 0; i < job->sibling_count; i++) {
        job->siblings[i].fail(result);
    }
    work_queue.wake_owners.broadcast();
}

// Run the given claimed task of a simple job, if any, and then others until
// there are none left to claim. Called without the lock held.
WEAK void run_simple_tasks(work *job, int i) {
    for (; i >= 0; i = job->claim_task(i + 1 < job->task.extent ? i + 1 : i)) {
        int result;
        if (job->task_fn) {
            result = halide_do_task(job->user_context, job->task_fn,
                                    job->task.min + i, job->task.closure);
        } else {
            result = halide_do_loop_task(job->user_context, job->task.fn,
                                         job->task.min + i, 1,
                                         job->task.closure, job);
        }
        if (result != halide_error_code_success) {
            halide_mutex_lock(&work_queue.mutex);
            record_failure(job, result);
            halide_mutex_unlock(&work_queue.mutex);
        }
    }
}

// Unlink and complete any finished non-blocking async jobs. Must be called
// with work_queue.mutex held; temporarily releases the lock while invoking
// completion hooks (which may free the job and enqueue dependent jobs).
WEAK void reap_completed_async_jobs_already_locked() {
    while (true) {
        work *completed_head = nullptr;
        work **completed_tail = &completed_head;
        int completed_count = 0;
        int promised_released = 0;

        work **prev_ptr = &work_queue.jobs;
        while (*prev_ptr != nullptr) {
            work *j = *prev_ptr;
            if (j->complete_async_fn != nullptr && !j->running()) {
                *prev_ptr = j->next_job;
                j->next_job = nullptr;
                promised_released += j->promised_threads;
                j->promised_threads = 0;
                *completed_tail = j;
                completed_tail = &j->next_job;
                completed_count++;
            } else {
                prev_ptr = &j->next_job;
            }
        }

        if (completed_count == 0) {
            return;
        }

        work_queue.threads_promised -= promised_released;
        halide_mutex_unlock(&work_queue.mutex);

        while (completed_head != nullptr) {
            work *next = completed_head->next_job;
            halide_complete_cpu_work_async_t fn = completed_head->complete_async_fn;
            void *ctx = completed_head->complete_async_ctx;
            int status = completed_head->exit_status;
            completed_head->complete_async_fn = nullptr;
            completed_head->complete_async_ctx = nullptr;
            fn(ctx, status);
            completed_head = next;
        }

        halide_mutex_lock(&work_queue.mutex);
        work_queue.async_jobs_in_flight -= completed_count;
        update_workers_active_already_locked();
        if (work_queue.async_jobs_in_flight == 0 && work_queue.owners_sleeping) {
            work_queue.wake_owners.broadcast();
        }
    }
}

// Drop this thread's reference to a simple job. The job may be destroyed as
// soon as the count reaches zero. Called without the lock held.
WEAK void release_simple_job(work *job) {
    const bool is_async = (job->complete_async_fn != nullptr);
    if (Synchronization::atomic_sub_fetch_sequentially_consistent(&job->active_workers, 1) == 0) {
        if (is_async) {
            halide_mutex_lock(&work_queue.mutex);
            reap_completed_async_jobs_already_locked();
            halide_mutex_unlock(&work_queue.mutex);
            return;
        }
        Synchronization::atomic_thread_fence_sequentially_consistent();
        int sleeping;
        Synchronization::atomic_load_relaxed(&work_queue.owners_sleeping, &sleeping);
        if (sleeping) {
            halide_mutex_lock(&work_queue.mutex);
            work_queue.wake_owners.broadcast();
            halide_mutex_unlock(&work_queue.mutex);
        }
    }
}

WEAK void worker_thread(void *);

WEAK void worker_thread_stall(work *owned_job, bool spin) {
    Synchronization::atomic_fetch_add_sequentially_consistent(&work_queue.owners_sleeping, 1);
    // Pairs with the fence in release_simple_job, which drops references
    // without the lock.
    Synchronization::atomic_thread_fence_sequentially_consistent();
    if (owned_job->running()) {
        work_queue.wake_owners.wait(&work_queue.mutex, spin, false);
    }
    Synchronization::atomic_fetch_sub_sequentially_consistent(&work_queue.owners_sleeping, 1);
}

// A worker that found work blocked only on an unavailable semaphore or too few
// unreserved threads.
WEAK void worker_thread_blocked() {
    work_queue.workers_blocked++;
    work_queue.wake_blocked.wait(&work_queue.mutex);
    work_queue.workers_blocked--;
}

// Wait to be handed something to do, and do it. Spin for a while first, so that
// the thread handing us work doesn't need to wake us. Simple jobs come with a
// reference already taken, so we can work on them, and then go idle again if
// there's nothing else to do, all without the lock. Called and returns with
// the lock held.
WEAK void worker_thread_idle(int me) {
    worker_t *w = &work_queue.workers[me - 1];
    bool idle = true;
    Synchronization::atomic_store_release(&w->idle, &idle);
    halide_mutex_unlock(&work_queue.mutex);

    while (true) {
        auto woken = [&]() {
            work *handoff;
            bool shutdown;
            Synchronization::atomic_load_relaxed(&w->handoff, &handoff);
            Synchronization::atomic_load_relaxed(&work_queue.shutdown, &shutdown);
            return handoff || shutdown;
        };
        int active;
        Synchronization::atomic_load_acquire(&work_queue.workers_active, &active);
        work *job = nullptr, *sleeping = asleep();
        if (!woken() && (me > active || !Synchronization::spin_until(woken)) &&
            Synchronization::atomic_cas_strong_sequentially_consistent(&w->handoff, &job, &sleeping)) {
            do {
                Synchronization::wait_on_address((uintptr_t *)&w->handoff, (uintptr_t)asleep());
                Synchronization::atomic_load_relaxed(&w->handoff, &job);
            } while (job == asleep());
        }

        // No one else touches the handoff until we're idle again.
        Synchronization::atomic_load_acquire(&w->handoff, &job);
        work *none = nullptr;
        Synchronization::atomic_store_relaxed(&w->handoff, &none);
        wake_owed_workers(2 * me);
        if (!job || job == look_for_work()) {
            break;
        }
        run_simple_tasks(job, w->handoff_task);

        Synchronization::atomic_load_relaxed(&work_queue.workers_active, &active);
        if (me > active) {
            release_simple_job(job);
            break;
        }

        // Go idle again, before releasing a synchronous job, so that its owner
        // can hand us more work as soon as it's done. Non-blocking async jobs
        // run completion continuations on release, so stay busy until they finish.
        if (job->complete_async_fn != nullptr) {
            release_simple_job(job);
            Synchronization::atomic_store_sequentially_consistent(&w->idle, &idle);
        } else {
            Synchronization::atomic_store_sequentially_consistent(&w->idle, &idle);
            release_simple_job(job);
        }
        Synchronization::atomic_thread_fence_sequentially_consistent();
        int pending;
        Synchronization::atomic_load_relaxed(&jobs_with_unclaimed_tasks, &pending);
        if (pending && !woken()) {
            halide_mutex_lock(&work_queue.mutex);
            if (claim_worker(w)) {
                return;
            }
            // We were handed something in the meantime.
            halide_mutex_unlock(&work_queue.mutex);
        }
    }
    halide_mutex_lock(&work_queue.mutex);
}

// Wake up to workers_to_wake idle workers. Hand the spinning ones, lowest
// numbered first so that the same workers tend to get the same tasks, a
// reference to a simple job among the given ones and a task to start on, so
// that they can work without the lock or contending with each other. The first
// job wants helpers_wanted helpers. Nothing else can reach the jobs until we
// publish the handoffs or release the lock. The handoffs are all decided before
// any are published, so that the stores to the workers can overlap. Sleeping
// ones are owed wakes instead. Returns how many workers it couldn't wake.
WEAK int wake_idle_workers_already_locked(work *jobs, int num_jobs, int workers_to_wake, int helpers_wanted) {
    work *handoffs[MAX_THREADS];
    int handoff_tasks[MAX_THREADS];
    int sleepers = 0;
    int j = 0;
    int i = 0;
    for (; i < work_queue.threads_created && workers_to_wake > 0; i++) {
        worker_t *w = &work_queue.workers[i];
        handoffs[i] = nullptr;
        bool idle;
        Synchronization::atomic_load_relaxed(&w->idle, &idle);
        if (!idle) {
            continue;
        }
        work *cur;
        Synchronization::atomic_load_relaxed(&w->handoff, &cur);
        if (cur == asleep()) {
            sleepers++;
            workers_to_wake--;
            continue;
        }
        if (!claim_worker(w)) {
            continue;
        }
        workers_to_wake--;
        handoffs[i] = look_for_work();
        handoff_tasks[i] = -1;
        while (j < num_jobs && !(jobs[j].simple() && helpers_wanted > 0)) {
            j++;
            helpers_wanted = j < num_jobs ? jobs[j].task.extent : 0;
        }
        if (j < num_jobs) {
            handoffs[i] = jobs + j;
            handoff_tasks[i] = jobs[j].claim_task(preferred_task(jobs + j, i + 1));
            jobs[j].active_workers++;
            helpers_wanted--;
        }
    }
    for (int k = 0; k < i; k++) {
        if (handoffs[k]) {
            hand_off(k, handoffs[k], handoff_tasks[k]);
        }
    }
    if (sleepers) {
        int owed, more;
        Synchronization::atomic_load_relaxed(&work_queue.wakes_owed, &owed);
        do {
            more = min(owed + sleepers, work_queue.threads_created);
        } while (!Synchronization::atomic_cas_weak_relacq_relaxed(&work_queue.wakes_owed, &owed, &more));
        wake_owed_workers(0);
    }
    return workers_to_wake;
}

// Called with the lock held. Owners pass the job they own and me = 0. Workers
// pass a null job and their thread number.
WEAK void worker_thread_already_locked(work *owned_job, int me) {

    // Set the first time this job stalls. Threads that don't own a job are
    // free to work on anything, so they never need it.
    int slot = -1;
    bool spun = false;

    while (owned_job ? owned_job->running() : !work_queue.shutdown) {
        if (!owned_job && me > work_queue.workers_active) {
            // Pass on any wake meant for a worker that could take the work.
            if (work_queue.jobs != nullptr) {
                wake_idle_workers_already_locked(nullptr, 0, 1, 0);
            }
            work_queue.wake_excess.wait(&work_queue.mutex, false);
            continue;
        }
        work *job = work_queue.jobs;
        work **prev_ptr = &work_queue.jobs;

        // Did we pass over a job that we could otherwise run, but for an
        // unavailable semaphore or too few unreserved threads? If so, a
        // future semaphore release or returned reservation (not just
        // newly-enqueued work) can make it runnable.
        bool blocked = false;

        if (owned_job && owned_job->exit_status == halide_error_code_success) {
            // If any enclosing job failed, fail this one and its siblings too,
            // as they may be waiting on semaphores that the failed job's
            // abandoned tasks would have released.
            work *failed = owned_job->parent_job;
            while (failed && failed->exit_status == halide_error_code_success) {
                failed = failed->parent_job;
            }
            if (failed) {
                record_failure(owned_job, failed->exit_status);
                continue;
            }
        }

        dump_job_state();

        // Find a job to run, preferring things near the top of the stack.
        while (job) {
            print_job(job, "", "Considering job ");

            if (!job->has_unclaimed_tasks()) {
                if (job->complete_async_fn == nullptr) {
                    // Its tasks were all claimed without the lock.
                    *prev_ptr = job->next_job;
                    job = job->next_job;
                } else {
                    // Keep async jobs linked until reap_completed_async_jobs_already_locked
                    // observes active_workers == 0 under the lock.
                    prev_ptr = &job->next_job;
                    job = job->next_job;
                }
                continue;
            }

            // Only schedule tasks with enough free worker threads
            // around to complete. They may get stolen later, but only
            // by tasks which can themselves use them to complete
            // work, so forward progress is made.
            work *parent = job->parent_job;
            int parent_workers = 0;
            if (parent) {
                Synchronization::atomic_load_relaxed(&parent->active_workers, &parent_workers);
            }
            int threads_available =
                (parent ?
                     max(parent_workers, 1) * parent->task.min_threads :
                     work_queue.workers_active + 1) -
                threads_reserved_in(parent);
            bool enough_threads = threads_available >= job->task.min_threads;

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

            if (!(enough_threads && can_use_this_thread_stack)) {
                log_message("Cannot start job " << job->task.name
                                                << " threads available: " << threads_available
                                                << " can use this thread's stack: " << can_use_this_thread_stack);
                blocked |= !enough_threads;
            } else if (job->make_runnable()) {
                break;
            } else {
                log_message("Cannot acquire semaphores for " << job->task.name);
                blocked = true;
            }
            prev_ptr = &(job->next_job);
            job = job->next_job;
        }

        if (!job) {
            // There is no runnable job. These are separate functions so that
            // they show up in profiles.
            if (owned_job) {
                worker_thread_stall(owned_job, !spun);
                spun = false;
            } else if (blocked) {
                worker_thread_blocked();
            } else {
                worker_thread_idle(me);
            }
            continue;
        }

        log_message("Working on job " << job->task.name);
        spun = false;

        // Increment the active_worker count so that other threads
        // are aware that this job is still in progress even
        // though there are no outstanding tasks for it.
        Synchronization::atomic_fetch_add_sequentially_consistent(&job->active_workers, 1);

        if (job->simple()) {
            halide_mutex_unlock(&work_queue.mutex);
            run_simple_tasks(job, job->claim_task(preferred_task(job, me)));
            release_simple_job(job);
            if (owned_job && !owned_job->has_unclaimed_tasks()) {
                // The threads that helped with our job will be taking the
                // lock to look for more work as they finish, so wait for
                // them without it.
                Synchronization::spin_until([&]() { return !owned_job->running(); }, false);
                spun = true;
            }
            halide_mutex_lock(&work_queue.mutex);
            continue;
        }

        // This job may nest arbitrarily deep before we look at the stack
        // again. If no blocked worker will be woken to look at the jobs we
        // passed over or left behind, wake an idle one.
        if (!owned_job && !work_queue.workers_blocked && (blocked || job->next_job)) {
            wake_idle_workers_already_locked(nullptr, 0, 1, 0);
        }

        threads_reserved_in(job->parent_job) += job->task.min_threads;

        int result = halide_error_code_success;

        if (job->task.serial) {
            // Remove it from the stack while we work on it
            *prev_ptr = job->next_job;

            // Release the lock and do the task, and any following ones whose
            // semaphores we can acquire. The scan above acquired the
            // semaphores for the first one.
            int start = job->claimed, end = start + 1;
            halide_mutex_unlock(&work_queue.mutex);
            while (true) {
                while (end < job->task.extent && job->make_runnable()) {
                    end++;
                }
                result = halide_do_loop_task(job->user_context, job->task.fn,
                                             job->task.min + start, end - start,
                                             job->task.closure, job);
                if (result != halide_error_code_success ||
                    end == job->task.extent ||
                    !job->make_runnable()) {
                    break;
                }
                start = end++;
            }
            halide_mutex_lock(&work_queue.mutex);

            job->claim_serial_tasks(end);

            // Put it back on the job stack, if it hasn't failed or finished.
            // No other thread has seen it since we took it, and its
            // semaphores may have been released in the meantime, so wake
            // someone to look at it.
            if (result == halide_error_code_success && job->has_unclaimed_tasks()) {
                job->next_job = work_queue.jobs;
                work_queue.jobs = job;
                if (work_queue.workers_blocked) {
                    work_queue.wake_blocked.broadcast();
                } else {
                    wake_idle_workers_already_locked(nullptr, 0, 1, 0);
                }
            } else if (job->complete_async_fn != nullptr) {
                job->next_job = work_queue.jobs;
                work_queue.jobs = job;
            }
        } else {
            // Claim a task. This job's tasks are only claimed with the lock
            // held, so there must be one.
            int claimed_task = job->task.min + job->claim_task(preferred_task(job, me));

            // Release the lock and do the task.
            halide_mutex_unlock(&work_queue.mutex);
            result = halide_do_loop_task(job->user_context, job->task.fn,
                                         claimed_task, 1,
                                         job->task.closure, job);
            halide_mutex_lock(&work_queue.mutex);
        }

        if (result != halide_error_code_success) {
            record_failure(job, result);
        }

        threads_reserved_in(job->parent_job) -= job->task.min_threads;
        if (job->task.min_threads && work_queue.workers_blocked) {
            work_queue.wake_blocked.broadcast();
        }

        // We are no longer active on this job
        const bool is_async = (job->complete_async_fn != nullptr);
        Synchronization::atomic_fetch_sub_sequentially_consistent(&job->active_workers, 1);

        log_message("Done working on job " << job->task.name);

        if (is_async) {
            if (!job->running()) {
                reap_completed_async_jobs_already_locked();
            }
        } else if (work_queue.owners_sleeping &&
                   (!job->running() || (job->task.serial && job->has_unclaimed_tasks()))) {
            // Wake owners if the job finished, or if it's a serial job put back
            // unfinished: a semaphore release that landed while we held it
            // couldn't hand it to anyone.
            work_queue.wake_owners.broadcast();
        }
    }

    if (owned_job) {
        // Remove the job from the stack, if it's still there.
        work **prev_ptr = &work_queue.jobs;
        while (*prev_ptr && *prev_ptr != owned_job) {
            prev_ptr = &(*prev_ptr)->next_job;
        }
        if (*prev_ptr) {
            *prev_ptr = owned_job->next_job;
        }
    }

    if (slot >= 0) {
        work_queue.stalled_jobs[slot]--;
    }
}

WEAK void worker_thread(void *arg) {
    halide_mutex_lock(&work_queue.mutex);
    worker_thread_already_locked(nullptr, (int)(uintptr_t)arg);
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

    // Some tasks require a minimum number of threads to make forward
    // progress. Also assume the blocking tasks need to run concurrently.
    int min_threads = 0;

    // Count how many workers to wake. Start at -1 when the calling thread
    // will contribute, or 0 for non-blocking async submissions.
    int workers_to_wake = caller_assists ? -1 : 0;

    // Whether stalled owners of other jobs could help with any of these.
    bool stealable = false;
    bool may_block = false;
    for (int i = 0; i < num_jobs; i++) {
        min_threads += jobs[i].task.min_threads;
        stealable |= jobs[i].task.min_threads == 0;
        may_block |= jobs[i].task.min_threads != 0 || jobs[i].task.num_semaphores != 0;
        workers_to_wake += jobs[i].task.serial ? 1 : jobs[i].task.extent;
    }

    if (task_parent == nullptr) {
        // Top-level jobs that may block aren't counted in any enclosing
        // min_threads, so make sure there's a thread for them too.
        if (may_block) {
            min_threads += 1;
        }
        work_queue.threads_promised += min_threads;
        if (!caller_assists) {
            work_queue.async_jobs_in_flight += num_jobs;
        }

        const int extra_caller_thread = caller_assists ? 1 : 0;
        const int target_pool_threads = work_queue.desired_threads_working - extra_caller_thread;
        while (work_queue.threads_created < MAX_THREADS &&
               ((work_queue.threads_created < target_pool_threads) ||
                (work_queue.threads_created + extra_caller_thread) - work_queue.threads_reserved < min_threads ||
                work_queue.threads_created + extra_caller_thread < work_queue.threads_promised)) {
            int n = work_queue.threads_created + 1;
            work_queue.workers[n - 1].thread = halide_spawn_thread(worker_thread, (void *)(uintptr_t)n);
            Synchronization::atomic_store_release(&work_queue.threads_created, &n);
        }
        update_workers_active_already_locked(min_threads);
    }
    // Push the jobs onto the stack.
    for (int i = num_jobs - 1; i >= 0; i--) {
        jobs[i].next_job = work_queue.jobs;
        jobs[i].siblings = &jobs[0];
        jobs[i].sibling_count = num_jobs;
        jobs[i].threads_reserved = 0;
        work_queue.jobs = jobs + i;
    }

    // Workers that go idle without the lock check this after marking
    // themselves idle, and we check whether they're idle after updating it,
    // so one of us will see the other.
    Synchronization::atomic_fetch_add_sequentially_consistent(&jobs_with_unclaimed_tasks, num_jobs);
    Synchronization::atomic_thread_fence_sequentially_consistent();

    const int helpers_wanted = jobs[0].task.extent - (caller_assists ? 1 : 0);
    workers_to_wake = wake_idle_workers_already_locked(jobs, num_jobs, workers_to_wake, helpers_wanted);

    // If there weren't enough idle workers, stalled owners may be able to
    // help. Blocked workers may be able to as well.
    if (workers_to_wake > 0 && stealable) {
        work_queue.wake_owners.broadcast();
    }
    if (work_queue.workers_blocked) {
        work_queue.wake_blocked.broadcast();
    }

    return task_parent ? 0 : min_threads;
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
    if (size == 1) {
        return halide_do_task(user_context, f, min, closure);
    }

    work job;
    job.task = {};
    job.task.min = min;
    job.task.extent = size;
    job.task.closure = closure;
    job.task_fn = f;
    job.init(user_context, nullptr);
    halide_mutex_lock(&work_queue.mutex);
    int promised = enqueue_work_already_locked(1, &job, nullptr);
    worker_thread_already_locked(&job, 0);
    work_queue.threads_promised -= promised;
    halide_mutex_unlock(&work_queue.mutex);
    return job.exit_status;
}

WEAK int halide_enqueue_cpu_work_async(void *user_context, work *job) {
    halide_complete_cpu_work_async_t fn = job->complete_async_fn;
    void *ctx = job->complete_async_ctx;
    if (job->task.extent <= 0) {
        job->complete_async_fn = nullptr;
        job->complete_async_ctx = nullptr;
        if (fn != nullptr) {
            fn(ctx, halide_error_code_success);
        }
        return halide_error_code_success;
    }

    job->init(user_context, nullptr, fn, ctx);

    halide_mutex_lock(&work_queue.mutex);
    job->promised_threads = enqueue_work_already_locked(1, job, nullptr, /*caller_assists=*/false);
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
        work *job = jobs + num_jobs++;
        job->task = tasks[i];
        job->task_fn = nullptr;
        job->init(user_context, (work *)task_parent);
    }

    if (num_jobs == 0) {
        return halide_error_code_success;
    }
    if (num_jobs == 1 && task_parent == nullptr &&
        jobs[0].task.num_semaphores == 0 && jobs[0].task.min_threads == 0 &&
        (jobs[0].task.serial || jobs[0].task.extent == 1)) {
        return halide_do_loop_task(user_context, jobs[0].task.fn,
                                   jobs[0].task.min, jobs[0].task.extent,
                                   jobs[0].task.closure, nullptr);
    }

    halide_mutex_lock(&work_queue.mutex);
    int promised = enqueue_work_already_locked(num_jobs, jobs, (work *)task_parent);
    int exit_status = halide_error_code_success;
    for (int i = 0; i < num_jobs; i++) {
        // It doesn't matter what order we join the tasks in, because
        // we'll happily assist with siblings too.
        worker_thread_already_locked(jobs + i, 0);
        if (jobs[i].exit_status != halide_error_code_success) {
            exit_status = jobs[i].exit_status;
        }
    }
    work_queue.threads_promised -= promised;
    if (promised != 0) {
        update_workers_active_already_locked();
    }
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
    if (work_queue.initialized) {
        update_workers_active_already_locked();
    }
    halide_mutex_unlock(&work_queue.mutex);
    return old;
}

WEAK int halide_get_num_threads() {
    halide_mutex_lock(&work_queue.mutex);
    int n = work_queue.desired_threads_working;
    halide_mutex_unlock(&work_queue.mutex);
    return n ? n : clamp_num_threads(default_desired_num_threads());
}

WEAK int halide_thread_pool_keep_awake(bool keep_awake) {
    if (keep_awake) {
        // Idle threads that are already asleep start spinning once the next
        // parallel loop wakes them.
        return Synchronization::atomic_add_fetch_sequentially_consistent(&Synchronization::keep_awake_count, 1);
    }

    // Threads spinning because of the count notice it dropping to zero on
    // their next poll and go to sleep, so there's nothing to wake here.
    int count;
    Synchronization::atomic_load_relaxed(&Synchronization::keep_awake_count, &count);
    int desired;
    do {
        if (count <= 0) {
            halide_error(nullptr, "halide_thread_pool_keep_awake(false) called without a matching halide_thread_pool_keep_awake(true).\n");
            return halide_error_code_generic_error;
        }
        desired = count - 1;
    } while (!Synchronization::atomic_cas_weak_relacq_relaxed(&Synchronization::keep_awake_count, &count, &desired));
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
            Synchronization::atomic_fetch_add_sequentially_consistent(&work_queue.owners_sleeping, 1);
            work_queue.wake_owners.wait(&work_queue.mutex, false, false);
            Synchronization::atomic_fetch_sub_sequentially_consistent(&work_queue.owners_sleeping, 1);
        }

        bool shutdown = true;
        Synchronization::atomic_store_release(&work_queue.shutdown, &shutdown);
        Synchronization::atomic_store_release(&work_queue.workers_active, &work_queue.threads_created);
        work_queue.wake_excess.broadcast();
        work_queue.wake_owners.broadcast();
        work_queue.wake_blocked.broadcast();
        // Workers that go idle without the lock check for shutdown after
        // marking themselves idle, so either they see it or we see that
        // they're idle.
        Synchronization::atomic_thread_fence_sequentially_consistent();
        wake_idle_workers_already_locked(nullptr, 0, work_queue.threads_created, 0);
        halide_mutex_unlock(&work_queue.mutex);

        // Wait until they leave
        for (int i = 0; i < work_queue.threads_created; i++) {
            halide_join_thread(work_queue.workers[i].thread);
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
        if (work_queue.workers_blocked) {
            work_queue.wake_blocked.broadcast();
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
