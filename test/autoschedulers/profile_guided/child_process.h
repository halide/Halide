#ifndef PGAS_CHILD_PROCESS_H
#define PGAS_CHILD_PROCESS_H

// Portable helpers for tests that fan work out to copies of themselves.

#include <algorithm>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace pgas_test {

#ifdef _WIN32
using ChildProcess = intptr_t;
#else
using ChildProcess = pid_t;
#endif

inline int current_process_id() {
#ifdef _WIN32
    return _getpid();
#else
    return (int)getpid();
#endif
}

// Starts `args[0]` with arguments `args`. Returns -1 on failure.
inline ChildProcess spawn_child(const std::vector<std::string> &args) {
#ifdef _WIN32
    // _spawnv joins its arguments with spaces, so quote any that contain one.
    std::vector<std::string> quoted;
    for (const std::string &a : args) {
        quoted.push_back(a.find_first_of(" \t") == std::string::npos ? a : "\"" + a + "\"");
    }
    std::vector<const char *> argv;
    for (const std::string &a : quoted) {
        argv.push_back(a.c_str());
    }
    argv.push_back(nullptr);
    return _spawnv(_P_NOWAIT, args[0].c_str(), argv.data());
#else
    std::vector<char *> argv;
    for (const std::string &a : args) {
        argv.push_back(const_cast<char *>(a.c_str()));
    }
    argv.push_back(nullptr);
    pid_t pid = -1;
    if (posix_spawn(&pid, args[0].c_str(), nullptr, nullptr, argv.data(), environ) != 0) {
        return -1;
    }
    return pid;
#endif
}

// Waits for `child` to finish. Returns true when it exited normally with status 0; `*status`
// receives the raw wait status.
inline bool wait_child(ChildProcess child, int *status) {
    *status = 0;
    if (child == -1) {
        return false;
    }
#ifdef _WIN32
    return _cwait(status, child, _WAIT_CHILD) == child && *status == 0;
#else
    return waitpid(child, status, 0) == child && WIFEXITED(*status) && WEXITSTATUS(*status) == 0;
#endif
}

// Waits for one of `running` to finish and removes it. Returns false if none could be reaped.
inline bool wait_any_child(std::vector<ChildProcess> &running) {
    if (running.empty()) {
        return false;
    }
#ifdef _WIN32
    // The CRT has no wait-for-any, so reap the oldest child.
    int status = 0;
    _cwait(&status, running.front(), _WAIT_CHILD);
    running.erase(running.begin());
    return true;
#else
    int status = 0;
    const pid_t pid = waitpid(-1, &status, 0);
    if (pid <= 0) {
        return false;
    }
    running.erase(std::remove(running.begin(), running.end(), pid), running.end());
    return true;
#endif
}

}  // namespace pgas_test

#endif  // PGAS_CHILD_PROCESS_H
