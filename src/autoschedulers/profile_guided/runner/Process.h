#ifndef HALIDE_PROFILE_GUIDED_RUNNER_PROCESS_H
#define HALIDE_PROFILE_GUIDED_RUNNER_PROCESS_H

#include <cstdint>

#ifndef _WIN32
#include <sys/types.h>
#endif

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Process helpers shared by the worker pool, the remote exec hook, and the candidate runner.

#ifdef _WIN32
// Creates a Job Object whose processes are killed when its last handle is closed, with
// `extra_limit_flags` (JOB_OBJECT_LIMIT_*) added and, when nonzero, a per-process committed memory
// cap of `process_memory_limit_bytes`. Returns the job HANDLE, or nullptr on failure.
void *create_kill_on_close_job(unsigned long extra_limit_flags = 0, uint64_t process_memory_limit_bytes = 0);

// Terminates `job` (if non-null) and `process`, then waits up to 2 s for `process` to exit.
void terminate_and_reap(void *job, void *process);
#else
// `waitpid(pid, status, 0)`, retried on EINTR.
pid_t waitpid_retry(pid_t pid, int *status);

// SIGKILLs process group `pid` and process `pid`, SIGCONTs the group so stopped members see the
// kill, and reaps `pid` into `*status`.
void terminate_and_reap(pid_t pid, int *status);
#endif

// The current process's physical footprint (XNU `phys_footprint`, which includes unified-memory
// GPU allocations); 0 on other platforms or on failure.
uint64_t query_phys_footprint_bytes();

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_RUNNER_PROCESS_H
