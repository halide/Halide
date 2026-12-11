#include "runner/WorkerPool.h"

#include "ASLog.h"
#include "runner/Process.h"
#include "runner/Protocol.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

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
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char **environ;
#endif
#endif

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

using Clock = std::chrono::steady_clock;

Clock::time_point after_sec(double sec) {
    return Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>((std::max)(0.0, sec)));
}

// A capped batch may run this far past its budget before compiles in flight are abandoned.
constexpr std::chrono::milliseconds kBatchCapSlack{2000};
// The cap applies only when it ends at least this long before the run deadline.
constexpr std::chrono::milliseconds kRunDeadlineMargin{2000};
// Batches shorter than this stop timing ready candidates `kShortBatchTimingGrace` after their budget.
constexpr double kShortBatchSec = 6.0;
constexpr std::chrono::milliseconds kShortBatchTimingGrace{2500};

struct BatchDeadlines {
    Clock::time_point start_by;  // no new compile starts after this
    Clock::time_point hard;      // compiles still running are abandoned
    Clock::time_point timing;    // ready candidates are skipped instead of timed
};

BatchDeadlines make_batch_deadlines(double budget_sec, std::optional<Clock::time_point> run_deadline,
                                    bool enforce_batch_hard_cap) {
    BatchDeadlines d;
    d.start_by = after_sec(budget_sec);
    // Only batches that explicitly reserve budget for downstream phases (Phase 3b protecting
    // Phase 3c) enforce `batch_cap`; Phase 3a/3c/4 allow an in-flight compile to finish up to the
    // run deadline so slow first waves are never aborted early.
    const Clock::time_point batch_cap = d.start_by + kBatchCapSlack;
    d.hard = run_deadline.has_value() ?
                 ((enforce_batch_hard_cap && batch_cap + kRunDeadlineMargin < *run_deadline) ?
                      batch_cap :
                      (std::max)(*run_deadline, d.start_by)) :
                 d.start_by;
    // Short micro-batches give ready workers only a bounded grace window past their budget, so
    // they cannot overrun by many seconds, while full-pipeline Phase 3a/3c batches never discard
    // an already-compiled candidate.
    d.timing = (budget_sec < kShortBatchSec) ?
                   (std::min)(d.hard, d.start_by + kShortBatchTimingGrace) :
                   d.hard;
    return d;
}

CandidateRunResult failed_result(const std::string &message, bool timed_out = false) {
    CandidateRunResult r;
    r.timed_out = timed_out;
    r.error_message = message;
    return r;
}

// -----------------------------------------------------------------------------
// One sandboxed `halide_profile_guided_worker --serve` child connected by a duplex byte stream.
// -----------------------------------------------------------------------------

#ifdef _WIN32

class ChildProcess {
public:
    ~ChildProcess() {
        kill();
        for (HANDLE h : {to_child_, from_child_, proc_, job_}) {
            if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    }

    bool spawn(const std::string &bin, uint64_t memory_limit_bytes, std::string *error) {
        SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        HANDLE in_read = nullptr, in_write = nullptr, out_read = nullptr, out_write = nullptr;
        if (!CreatePipe(&in_read, &in_write, &sa, 0) || !CreatePipe(&out_read, &out_write, &sa, 0)) {
            *error = "CreatePipe failed (Win32 error " + std::to_string(GetLastError()) + ")";
            for (HANDLE h : {in_read, in_write, out_read, out_write}) {
                if (h != nullptr) {
                    CloseHandle(h);
                }
            }
            return false;
        }
        SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
        HANDLE null_err = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                      OPEN_EXISTING, 0, nullptr);

        // Inherit exactly this child's pipe ends: a sibling worker holding them would keep the pipe
        // open after this child dies and hide the EOF that signals the crash.
        HANDLE inherit[3] = {in_read, out_write, null_err};
        SIZE_T attr_bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_bytes);
        std::vector<char> attr_buf(attr_bytes);
        auto *attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
        InitializeProcThreadAttributeList(attrs, 1, 0, &attr_bytes);
        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                  null_err != INVALID_HANDLE_VALUE ? sizeof(inherit) : 2 * sizeof(HANDLE),
                                  nullptr, nullptr);

        STARTUPINFOEXA si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = in_read;
        si.StartupInfo.hStdOutput = out_write;
        si.StartupInfo.hStdError = null_err;
        si.lpAttributeList = attrs;

        std::string cmdline = "\"" + bin + "\" --serve";
        std::vector<char> cmd(cmdline.begin(), cmdline.end());
        cmd.push_back('\0');
        PROCESS_INFORMATION pi{};
        const BOOL created = CreateProcessA(bin.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                            CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                                            nullptr, nullptr, &si.StartupInfo, &pi);
        const DWORD create_error = GetLastError();
        DeleteProcThreadAttributeList(attrs);
        CloseHandle(in_read);
        CloseHandle(out_write);
        if (null_err != INVALID_HANDLE_VALUE) {
            CloseHandle(null_err);
        }
        to_child_ = in_write;
        from_child_ = out_read;
        if (!created) {
            *error = "CreateProcessA failed for '" + bin + "' (Win32 error " + std::to_string(create_error) + ")";
            return false;
        }

        // Kill-on-close job: the worker dies with this handle (or with the plugin's host process)
        // and is capped at the per-candidate memory limit plus JIT headroom.
        job_ = static_cast<HANDLE>(create_kill_on_close_job(
            JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION,
            memory_limit_bytes > 0 ? memory_limit_bytes + kJitHeadroomBytes : 0));
        if (job_ != nullptr) {
            if (!AssignProcessToJobObject(job_, pi.hProcess)) {
                aslog(1) << "ProfileGuided: AssignProcessToJobObject failed for worker (Win32 error "
                         << GetLastError() << "); its memory limit is not enforced.\n";
            }
        }
        proc_ = pi.hProcess;
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        return true;
    }

    bool write(const std::string &bytes) {
        size_t off = 0;
        while (off < bytes.size()) {
            DWORD wrote = 0;
            const DWORD chunk = static_cast<DWORD>((std::min)(bytes.size() - off, size_t{1} << 20));
            if (!WriteFile(to_child_, bytes.data() + off, chunk, &wrote, nullptr) || wrote == 0) {
                return false;
            }
            off += wrote;
        }
        return true;
    }

    // Blocking read; returns 0 once the child has exited.
    size_t read(char *buf, size_t cap) {
        DWORD got = 0;
        if (!ReadFile(from_child_, buf, static_cast<DWORD>(cap), &got, nullptr)) {
            return 0;
        }
        return got;
    }

    void kill() {
        if (proc_ == nullptr || exited_) {
            return;
        }
        terminate_and_reap(job_, proc_);
        exited_ = true;
    }

    // Freezes / thaws every thread of the child so a timing run elsewhere sees an idle machine.
    void set_suspended(bool suspended) {
        using NtProcessFn = LONG(NTAPI *)(HANDLE);
        static const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        static const auto suspend_fn = reinterpret_cast<NtProcessFn>(GetProcAddress(ntdll, "NtSuspendProcess"));
        static const auto resume_fn = reinterpret_cast<NtProcessFn>(GetProcAddress(ntdll, "NtResumeProcess"));
        const NtProcessFn fn = suspended ? suspend_fn : resume_fn;
        if (proc_ != nullptr && !exited_ && fn != nullptr) {
            fn(proc_);
        }
    }

    // Describes why the child stopped (call after the stream reached EOF).
    CandidateRunResult exit_result() {
        DWORD code = 0;
        if (proc_ != nullptr) {
            WaitForSingleObject(proc_, 2000);
            GetExitCodeProcess(proc_, &code);
        }
        CandidateRunResult r;
        // STATUS_NO_MEMORY / STATUS_COMMITMENT_LIMIT
        r.out_of_memory = (code == 0xC0000017u || code == 0xC000012Du);
        std::ostringstream err;
        err << "Worker crashed or OOM with exit code 0x" << std::hex << code << " (" << std::dec << code << ")";
        r.error_message = err.str();
        return r;
    }

private:
    HANDLE to_child_ = nullptr;
    HANDLE from_child_ = nullptr;
    HANDLE proc_ = nullptr;
    HANDLE job_ = nullptr;
    bool exited_ = false;
};

#else  // POSIX

// Shared libraries on macOS cannot reference `environ` directly.
char **host_environ() {
#ifdef __APPLE__
    return *_NSGetEnviron();
#else
    return environ;
#endif
}

class ChildProcess {
public:
    ~ChildProcess() {
        kill();
        for (int fd : {to_child_, from_child_}) {
            if (fd >= 0) {
                close(fd);
            }
        }
    }

    bool spawn(const std::string &bin, uint64_t memory_limit_bytes, std::string *error) {
        // Build the child's environment before forking: only async-signal-safe calls may run
        // between fork() and exec() in a multithreaded host.
        std::vector<std::string> env_strings;
        for (char **e = host_environ(); e != nullptr && *e != nullptr; ++e) {
            if (std::strncmp(*e, "PGAS_PARENT_PID=", 16) != 0) {
                env_strings.emplace_back(*e);
            }
        }
        env_strings.push_back("PGAS_PARENT_PID=" + std::to_string(getpid()));
        std::vector<char *> envp;
        envp.reserve(env_strings.size() + 1);
        for (std::string &s : env_strings) {
            envp.push_back(s.data());
        }
        envp.push_back(nullptr);
        char *argv_exec[] = {const_cast<char *>(bin.c_str()), const_cast<char *>("--serve"), nullptr};

        // A socket pair (rather than pipes) lets writes to a dead child fail with EPIPE instead of
        // raising SIGPIPE in the host process.
        int in_fds[2] = {-1, -1}, out_fds[2] = {-1, -1};
        auto close_all = [&]() {
            for (int fd : {in_fds[0], in_fds[1], out_fds[0], out_fds[1]}) {
                if (fd >= 0) {
                    close(fd);
                }
            }
        };
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, in_fds) != 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, out_fds) != 0) {
            *error = std::string("socketpair() failed: ") + std::strerror(errno);
            close_all();
            return false;
        }
        for (int fd : {in_fds[0], in_fds[1], out_fds[0], out_fds[1]}) {
            fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(in_fds[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        pid_ = fork();
        if (pid_ < 0) {
            *error = std::string("fork() failed: ") + std::strerror(errno);
            close_all();
            return false;
        }
        if (pid_ == 0) {
            setpgid(0, 0);
            // Restore default SIGHUP/SIGTERM disposition (e.g. if parent ran under `nohup`) so
            // kernel SIGHUP+SIGCONT delivery to an orphaned stopped process group terminates cleanly.
            std::signal(SIGHUP, SIG_DFL);
            std::signal(SIGTERM, SIG_DFL);
            struct rlimit core_rl{};
            setrlimit(RLIMIT_CORE, &core_rl);
#if defined(__linux__) && !defined(HALIDE_INTERNAL_USING_ASAN)
            if (memory_limit_bytes > 0) {
                constexpr uint64_t kVasHeadroomBytes = 2048ULL << 20;
                struct rlimit as_rl{};
                if (getrlimit(RLIMIT_AS, &as_rl) == 0) {
                    const rlim_t lim = static_cast<rlim_t>(memory_limit_bytes + kVasHeadroomBytes);
                    if (as_rl.rlim_max == RLIM_INFINITY || lim < as_rl.rlim_max) {
                        as_rl.rlim_cur = lim;
                        setrlimit(RLIMIT_AS, &as_rl);
                    }
                }
            }
#else
            (void)memory_limit_bytes;
#endif
            dup2(in_fds[1], STDIN_FILENO);
            dup2(out_fds[1], STDOUT_FILENO);
            execve(bin.c_str(), argv_exec, envp.data());
            _exit(127);
        }
        // Also set the child's process group from the parent so a SIGSTOP/SIGKILL sent to `-pid_`
        // reaches it even if the child has not run its own setpgid() yet. Failure (EACCES once the
        // child has exec'd) is harmless: the child set it itself by then.
        setpgid(pid_, pid_);
        close(in_fds[1]);
        close(out_fds[1]);
        to_child_ = in_fds[0];
        from_child_ = out_fds[0];
        return true;
    }

    bool write(const std::string &bytes) {
#ifdef MSG_NOSIGNAL
        constexpr int kFlags = MSG_NOSIGNAL;
#else
        constexpr int kFlags = 0;
#endif
        size_t off = 0;
        while (off < bytes.size()) {
            const ssize_t n = send(to_child_, bytes.data() + off, bytes.size() - off, kFlags);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                return false;
            }
            off += static_cast<size_t>(n);
        }
        return true;
    }

    size_t read(char *buf, size_t cap) {
        while (true) {
            const ssize_t n = ::read(from_child_, buf, cap);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return n > 0 ? static_cast<size_t>(n) : 0;
        }
    }

    void kill() {
        if (pid_ <= 0 || reaped_) {
            return;
        }
        terminate_and_reap(pid_, &status_);
        reaped_ = true;
    }

    void set_suspended(bool suspended) {
        if (pid_ > 0 && !reaped_) {
            ::kill(-pid_, suspended ? SIGSTOP : SIGCONT);
        }
    }

    CandidateRunResult exit_result() {
        reap();
        CandidateRunResult r;
        if (WIFSIGNALED(status_)) {
            const int sig = WTERMSIG(status_);
            r.out_of_memory = (sig == SIGKILL);
            r.error_message = "Worker terminated by signal " + std::to_string(sig);
        } else if (WIFEXITED(status_)) {
            const int code = WEXITSTATUS(status_);
            r.out_of_memory = (code == kWorkerOomExitStatus);
            r.error_message = r.out_of_memory ?
                                  "Worker exceeded memory_limit_bytes (exit status " + std::to_string(code) + ")" :
                                  ("Worker exited with status " + std::to_string(code));
        } else {
            r.error_message = "Worker exited abnormally";
        }
        return r;
    }

private:
    void reap() {
        if (pid_ <= 0 || reaped_) {
            return;
        }
        waitpid_retry(pid_, &status_);
        reaped_ = true;
    }

    pid_t pid_ = -1;
    int to_child_ = -1;
    int from_child_ = -1;
    int status_ = 0;
    bool reaped_ = false;
};

#endif

// -----------------------------------------------------------------------------
// Pool
// -----------------------------------------------------------------------------

struct PoolEvent {
    size_t worker = 0;
    uint64_t generation = 0;
    WorkerFrame frame;  // command "EXIT" when the worker's stream closed
};

class EventQueue {
public:
    void push(PoolEvent ev) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            events_.push_back(std::move(ev));
        }
        cv_.notify_one();
    }

    bool pop(Clock::time_point deadline, PoolEvent *out) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!cv_.wait_until(lock, deadline, [&] { return !events_.empty(); })) {
            return false;
        }
        *out = std::move(events_.front());
        events_.pop_front();
        return true;
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<PoolEvent> events_;
};

class WorkerPool {
public:
    void begin_run(double budget_sec) {
        std::lock_guard<std::mutex> api_lock(api_mutex_);
        run_deadline_ = after_sec(budget_sec);
    }

    std::optional<std::vector<CandidateRunResult>> evaluate(const WorkerPoolConfig &config,
                                                            const WorkerPoolBatch &batch,
                                                            double budget_sec,
                                                            bool enforce_batch_hard_cap) {
        std::lock_guard<std::mutex> api_lock(api_mutex_);
        configure(config);

        Batch b{batch, std::vector<CandidateRunResult>(batch.requests.size()),
                std::vector<bool>(batch.requests.size(), false), compile_sec_[batch.pipeline_key]};
        const BatchDeadlines deadlines = make_batch_deadlines(budget_sec, run_deadline_, enforce_batch_hard_cap);
        active_.assign(workers_.size(), std::nullopt);
        size_t next = 0;
        auto may_start = [&]() {
            const Clock::time_point now = Clock::now();
            if (now >= deadlines.start_by) {
                return false;
            }
            // Always allow the first candidate in a non-empty batch to launch, so a slightly
            // conservative `start_by` never aborts the batch in 0 ms.
            if (next == 0) {
                return true;
            }
            return b.compile_sec.empty() || now + to_duration(median(b.compile_sec)) <= deadlines.start_by;
        };

        while (true) {
            for (size_t w = 0; w < workers_.size() && next < b.spec.requests.size() && may_start(); ++w) {
                if (active_[w].has_value()) {
                    continue;
                }
                std::string error;
                if (!start(w, next, b, &error)) {
                    if (next == 0 && !any_worker_alive()) {
                        return std::nullopt;  // no worker process can run at all
                    }
                    b.results[next] = failed_result(error);
                    b.done[next] = true;
                }
                ++next;
            }
            if (std::none_of(active_.begin(), active_.end(), [](const auto &s) { return s.has_value(); })) {
                break;
            }
            PoolEvent ev;
            if (!next_event(deadlines.hard, &ev)) {
                for (size_t w = 0; w < active_.size(); ++w) {
                    if (active_[w].has_value()) {
                        // The elapsed time is a lower bound on this compile; recording it keeps later
                        // budget decisions (e.g. verification) from assuming compiles are cheap.
                        CandidateRunResult r = failed_result("Worker compile exceeded the run budget", /*timed_out=*/true);
                        r.compile_sec = elapsed_compile_sec(*active_[w]);
                        b.compile_sec.push_back(r.compile_sec);
                        finish(w, b, std::move(r));
                        retire(w);
                    }
                }
                break;
            }
            on_event(ev, b, config, deadlines.timing);
        }

        for (size_t i = 0; i < b.results.size(); ++i) {
            if (!b.done[i]) {
                b.results[i] = failed_result("Batch budget expired", /*timed_out=*/true);
                b.results[i].budget_skipped = true;
            }
        }
        return std::move(b.results);
    }

    void shutdown() {
        std::lock_guard<std::mutex> api_lock(api_mutex_);
        for (size_t w = 0; w < workers_.size(); ++w) {
            if (workers_[w].proc) {
                workers_[w].proc->write(encode_worker_frame("QUIT", 0));
            }
            retire(w);
        }
        workers_.clear();
        deferred_.clear();
        compile_sec_.clear();
        run_deadline_.reset();
    }

private:
    struct Slot {
        size_t index;      // candidate index in the batch
        uint64_t eval_id;  // pool-unique, so replies from abandoned evaluations are ignored
        Clock::time_point started;
        Clock::duration paused{0};  // time this worker spent suspended while another timed
        double compile_sec = 0.0;   // active compile duration recorded at READY
    };
    struct Worker {
        std::unique_ptr<ChildProcess> proc;
        std::thread reader;
        uint64_t generation = 0;
        uint64_t loaded_key = 0;
    };
    struct Batch {
        const WorkerPoolBatch &spec;
        std::vector<CandidateRunResult> results;
        std::vector<bool> done;
        std::vector<double> &compile_sec;  // observed compile durations for this pipeline
    };

    static double elapsed_compile_sec(const Slot &s) {
        const Clock::duration d = (Clock::now() - s.started) - s.paused;
        return (std::max)(0.0, std::chrono::duration<double>(d).count());
    }

    static Clock::duration to_duration(double sec) {
        return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(sec));
    }

    static double median(std::vector<double> v) {
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        return v[v.size() / 2];
    }

    bool any_worker_alive() const {
        return std::any_of(workers_.begin(), workers_.end(), [](const Worker &wk) { return wk.proc != nullptr; });
    }

    // Sends candidate `index` to worker `w` (loading the batch's pipeline first if needed).
    bool start(size_t w, size_t index, Batch &b, std::string *error) {
        if (!ensure_worker(w, error)) {
            return false;
        }
        Worker &wk = workers_[w];
        const std::string &request = b.spec.requests[index];
        bool sent = true;
        if (wk.loaded_key != b.spec.pipeline_key) {
            sent = wk.proc->write(encode_worker_frame("LOAD", b.spec.pipeline_key, b.spec.hlpipe_path + "\n" + request));
            wk.loaded_key = b.spec.pipeline_key;
        }
        const uint64_t eval_id = next_eval_id_++;
        if (!(sent && wk.proc->write(encode_worker_frame("EVAL", eval_id, request)))) {
            *error = wk.proc->exit_result().error_message;
            retire(w);
            return false;
        }
        active_[w] = Slot{index, eval_id, Clock::now()};
        return true;
    }

    void finish(size_t w, Batch &b, CandidateRunResult result) {
        if (active_[w]->compile_sec > 0.0) {
            result.compile_sec = active_[w]->compile_sec;
        }
        b.results[active_[w]->index] = std::move(result);
        b.done[active_[w]->index] = true;
        active_[w].reset();
    }

    void on_event(const PoolEvent &ev, Batch &b, const WorkerPoolConfig &config, Clock::time_point timing_deadline) {
        const size_t w = ev.worker;
        const std::string &cmd = ev.frame.command;
        if (cmd == "LOADFAIL") {
            workers_[w].loaded_key = 0;  // the queued EVAL reports the failure
            return;
        }
        if (cmd == "EXIT" || cmd == "BAD") {
            if (active_[w].has_value()) {
                finish(w, b, workers_[w].proc ? workers_[w].proc->exit_result() : failed_result("Worker exited"));
            }
            retire(w);
            return;
        }
        if (!active_[w].has_value() || ev.frame.id != active_[w]->eval_id) {
            return;
        }
        if (cmd == "RESULT") {  // failed before compiling finished
            finish(w, b, CandidateRunResult::deserialize_text(ev.frame.payload));
        } else if (cmd == "READY") {
            active_[w]->compile_sec = elapsed_compile_sec(*active_[w]);
            b.compile_sec.push_back(active_[w]->compile_sec);
            time_ready_candidate(w, b, config, timing_deadline);
        }
    }

    // Times worker `w`'s compiled candidate with every other worker suspended, so measurements
    // never compete with compilation for cores, caches or memory bandwidth.
    void time_ready_candidate(size_t w, Batch &b, const WorkerPoolConfig &config, Clock::time_point timing_deadline) {
        std::vector<size_t> frozen;
        const Clock::time_point freeze_started = Clock::now();
        for (size_t u = 0; u < workers_.size(); ++u) {
            if (u != w && active_[u].has_value() && workers_[u].proc) {
                workers_[u].proc->set_suspended(true);
                frozen.push_back(u);
            }
        }
        const uint64_t eval_id = active_[w]->eval_id;
        const bool expired = Clock::now() >= timing_deadline;
        if (!workers_[w].proc->write(encode_worker_frame(expired ? "SKIP" : "GO", eval_id))) {
            finish(w, b, workers_[w].proc->exit_result());
            retire(w);
        } else {
            const Clock::time_point exec_deadline = after_sec(config.exec_timeout_sec);
            while (active_[w].has_value()) {
                PoolEvent ev;
                if (!pop_live_event(exec_deadline, &ev)) {
                    finish(w, b, failed_result("Worker timed out during execution", /*timed_out=*/true));
                    retire(w);
                    break;
                }
                if (ev.worker != w) {
                    deferred_.push_back(std::move(ev));  // handled once the timing run is over
                    continue;
                }
                if (ev.frame.command == "RESULT" && ev.frame.id == eval_id) {
                    finish(w, b, CandidateRunResult::deserialize_text(ev.frame.payload));
                } else if (ev.frame.command == "EXIT" || ev.frame.command == "BAD") {
                    finish(w, b, workers_[w].proc->exit_result());
                    retire(w);
                }
            }
        }
        const Clock::duration freeze_elapsed = Clock::now() - freeze_started;
        for (size_t u : frozen) {
            if (active_[u].has_value()) {
                active_[u]->paused += freeze_elapsed;
            }
            if (workers_[u].proc) {
                workers_[u].proc->set_suspended(false);
            }
        }
    }

    void configure(const WorkerPoolConfig &config) {
        const size_t want = static_cast<size_t>((std::max)(1, config.num_workers));
        if (config.worker_bin != worker_bin_ || config.memory_limit_bytes != memory_limit_bytes_) {
            for (size_t w = 0; w < workers_.size(); ++w) {
                retire(w);
            }
            workers_.clear();
            worker_bin_ = config.worker_bin;
            memory_limit_bytes_ = config.memory_limit_bytes;
        }
        while (workers_.size() > want) {
            retire(workers_.size() - 1);
            workers_.pop_back();
        }
        workers_.resize(want);
    }

    bool ensure_worker(size_t w, std::string *error) {
        Worker &wk = workers_[w];
        if (wk.proc) {
            return true;
        }
        auto proc = std::make_unique<ChildProcess>();
        if (!proc->spawn(worker_bin_, memory_limit_bytes_, error)) {
            return false;
        }
        wk.proc = std::move(proc);
        wk.generation = next_generation_++;
        wk.loaded_key = 0;
        ChildProcess *raw = wk.proc.get();
        const uint64_t gen = wk.generation;
        wk.reader = std::thread([this, raw, w, gen]() {
            WorkerFrameDecoder decoder;
            std::vector<char> buf(1 << 16);
            while (true) {
                const size_t got = raw->read(buf.data(), buf.size());
                if (got == 0) {
                    break;
                }
                decoder.append(buf.data(), got);
                WorkerFrame frame;
                while (decoder.pop(&frame)) {
                    events_.push(PoolEvent{w, gen, std::move(frame)});
                }
            }
            events_.push(PoolEvent{w, gen, WorkerFrame{"EXIT", 0, std::string()}});
        });
        return true;
    }

    void retire(size_t w) {
        Worker &wk = workers_[w];
        if (wk.proc) {
            wk.proc->kill();
        }
        if (wk.reader.joinable()) {
            wk.reader.join();
        }
        wk.proc.reset();
        wk.loaded_key = 0;
        wk.generation = 0;
    }

    bool is_live(const PoolEvent &ev) const {
        return ev.worker < workers_.size() && workers_[ev.worker].generation != 0 &&
               workers_[ev.worker].generation == ev.generation;
    }

    // Next event from a live worker generation; events from retired workers are dropped.
    bool pop_live_event(Clock::time_point deadline, PoolEvent *ev) {
        while (events_.pop(deadline, ev)) {
            if (is_live(*ev)) {
                return true;
            }
        }
        return false;
    }

    // Like `pop_live_event`, but first drains events deferred during a timing run.
    bool next_event(Clock::time_point deadline, PoolEvent *ev) {
        while (!deferred_.empty()) {
            *ev = std::move(deferred_.front());
            deferred_.pop_front();
            if (is_live(*ev)) {
                return true;
            }
        }
        return pop_live_event(deadline, ev);
    }

    std::mutex api_mutex_;
    EventQueue events_;
    std::deque<PoolEvent> deferred_;
    std::vector<Worker> workers_;
    std::vector<std::optional<Slot>> active_;  // per worker: candidate it is compiling/running
    std::map<uint64_t, std::vector<double>> compile_sec_;
    std::optional<Clock::time_point> run_deadline_;
    std::string worker_bin_;
    uint64_t memory_limit_bytes_ = 0;
    uint64_t next_generation_ = 1;
    uint64_t next_eval_id_ = 1;
};

// Intentionally leaked: joining reader threads from a DLL's static destructors can deadlock under
// the Windows loader lock. Workers live in kill-on-close jobs / process groups and die with the host.
WorkerPool &global_pool() {
    static WorkerPool *pool = new WorkerPool();
    return *pool;
}

}  // namespace

std::optional<std::vector<CandidateRunResult>> evaluate_on_worker_pool(const WorkerPoolConfig &config,
                                                                       const WorkerPoolBatch &batch,
                                                                       double budget_sec,
                                                                       bool enforce_batch_hard_cap) {
    if (batch.requests.empty()) {
        return std::vector<CandidateRunResult>{};
    }
    return global_pool().evaluate(config, batch, budget_sec, enforce_batch_hard_cap);
}

void begin_worker_pool_run(double budget_sec) {
    global_pool().begin_run(budget_sec);
}

void shutdown_worker_pool() {
    global_pool().shutdown();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
