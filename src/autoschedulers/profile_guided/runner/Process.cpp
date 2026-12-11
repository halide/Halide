#include "runner/Process.h"

#include <algorithm>
#include <limits>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <sys/wait.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#endif

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

#ifdef _WIN32

void *create_kill_on_close_job(unsigned long extra_limit_flags, uint64_t process_memory_limit_bytes) {
    HANDLE job = CreateJobObjectA(nullptr, nullptr);
    if (job != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | extra_limit_flags;
        if (process_memory_limit_bytes > 0) {
            jeli.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
            jeli.ProcessMemoryLimit = static_cast<SIZE_T>(
                (std::min)(process_memory_limit_bytes, static_cast<uint64_t>((std::numeric_limits<SIZE_T>::max)())));
        }
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }
    return job;
}

void terminate_and_reap(void *job, void *process) {
    if (job != nullptr) {
        TerminateJobObject(static_cast<HANDLE>(job), 1);
    }
    TerminateProcess(static_cast<HANDLE>(process), 1);
    WaitForSingleObject(static_cast<HANDLE>(process), 2000);
}

#else

pid_t waitpid_retry(pid_t pid, int *status) {
    pid_t r;
    while ((r = waitpid(pid, status, 0)) < 0 && errno == EINTR) {
    }
    return r;
}

void terminate_and_reap(pid_t pid, int *status) {
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    kill(-pid, SIGCONT);
    waitpid_retry(pid, status);
}

#endif

uint64_t query_phys_footprint_bytes() {
#ifdef __APPLE__
    task_vm_info_data_t vm_info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm_info), &count) == KERN_SUCCESS) {
        return static_cast<uint64_t>(vm_info.phys_footprint);
    }
#endif
    return 0;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
