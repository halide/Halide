#include "RemoteHook.h"

#include "ASLog.h"
#include "JsonParser.h"
#include "TraceAnalyzer.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

namespace fs = std::filesystem;

class ScopedTempDir {
    std::string path_;

public:
    ScopedTempDir()
        : path_(dir_make_temp()) {
    }

    ~ScopedTempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            fs::remove_all(fs::path(path_), ec);
        }
    }

    const std::string &path() const {
        return path_;
    }

    ScopedTempDir(const ScopedTempDir &) = delete;
    ScopedTempDir &operator=(const ScopedTempDir &) = delete;
};

// Writes `content` atomically/truncating in binary mode to `path`; returns false on I/O failure.
bool write_text_file(const std::string &path, const std::string &content) {
    std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    return out.good();
}

// Reads the entire file at `path` into `*out`; returns false if missing or unreadable.
bool read_text_file(const std::string &path, std::string *out) {
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in.is_open()) {
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
        return false;
    }
    *out = ss.str();
    return true;
}

#ifdef _WIN32

struct UniqueWinHandle {
    HANDLE h = nullptr;

    UniqueWinHandle() = default;
    explicit UniqueWinHandle(HANDLE handle)
        : h(handle) {
    }

    ~UniqueWinHandle() {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }

    UniqueWinHandle(const UniqueWinHandle &) = delete;
    UniqueWinHandle &operator=(const UniqueWinHandle &) = delete;

    UniqueWinHandle(UniqueWinHandle &&other) noexcept
        : h(other.h) {
        other.h = nullptr;
    }

    UniqueWinHandle &operator=(UniqueWinHandle &&other) noexcept {
        if (this != &other) {
            if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
            h = other.h;
            other.h = nullptr;
        }
        return *this;
    }
};

// Quotes `arg` according to Win32 CommandLineToArgvW backslash/quote escaping rules.
std::string quote_win32_arg(const std::string &arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
        return arg;
    }
    std::string out = "\"";
    for (size_t i = 0; i < arg.size();) {
        size_t num_backslashes = 0;
        while (i < arg.size() && arg[i] == '\\') {
            ++i;
            ++num_backslashes;
        }
        if (i == arg.size()) {
            out.append(num_backslashes * 2, '\\');
            break;
        }
        if (arg[i] == '"') {
            out.append(num_backslashes * 2 + 1, '\\');
            out.push_back('"');
            ++i;
        } else {
            out.append(num_backslashes, '\\');
            out.push_back(arg[i]);
            ++i;
        }
    }
    out.push_back('"');
    return out;
}

// Case-insensitive ASCII suffix check used to detect `.bat` and `.cmd` hooks.
bool ends_with_ci(const std::string &s, const char *suffix) {
    const size_t slen = std::strlen(suffix);
    if (s.size() < slen) {
        return false;
    }
    const size_t off = s.size() - slen;
    for (size_t i = 0; i < slen; ++i) {
        char a = s[off + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<char>(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = static_cast<char>(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

// Creates a Win32 JobObject configured to terminate all child processes when closed.
UniqueWinHandle create_kill_on_close_job() {
    UniqueWinHandle job(CreateJobObjectA(nullptr, nullptr));
    if (job.h != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }
    return job;
}

// Builds the Win32 `CreateProcessA` command line, wrapping shell expressions and `.bat`/`.cmd` scripts in `cmd.exe`.
std::string build_win32_hook_command_line(const std::string &exec_hook,
                                          const std::string &bundle_dir,
                                          const std::string &result_file,
                                          const std::string &timeout_str) {
    const std::string args_tail = quote_win32_arg(bundle_dir) + " " +
                                  quote_win32_arg(result_file) + " " +
                                  quote_win32_arg(timeout_str);
    if (!file_exists(exec_hook)) {
        return "cmd.exe /d /s /c \"" + exec_hook + " " + args_tail + "\"";
    }
    if (ends_with_ci(exec_hook, ".bat") || ends_with_ci(exec_hook, ".cmd")) {
        return "cmd.exe /d /s /c \"" + quote_win32_arg(exec_hook) + " " + args_tail + "\"";
    }
    return quote_win32_arg(exec_hook) + " " + args_tail;
}

// Spawns `exec_hook` inside a kill-on-close JobObject and waits up to `timeout_sec`, populating `*timed_out_out`, `*exit_code_out`, or `*spawn_err_out`.
bool invoke_hook_with_timeout(const std::string &exec_hook,
                              const std::string &bundle_dir,
                              const std::string &result_file,
                              const std::string &timeout_str,
                              double timeout_sec,
                              bool *timed_out_out,
                              int *exit_code_out,
                              std::string *spawn_err_out) {
    *timed_out_out = false;
    *exit_code_out = -1;

    UniqueWinHandle job = create_kill_on_close_job();
    const std::string cmdline =
        build_win32_hook_command_line(exec_hook, bundle_dir, result_file, timeout_str);
    std::vector<char> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back('\0');

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    const BOOL created = CreateProcessA(
        nullptr,
        cmd_buf.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_SUSPENDED | CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);
    if (!created) {
        *spawn_err_out = "CreateProcessA failed for exec_hook '" + exec_hook +
                         "' (Win32 error " + std::to_string(GetLastError()) + ")";
        return false;
    }

    UniqueWinHandle proc_handle(pi.hProcess);
    UniqueWinHandle thread_handle(pi.hThread);

    // Assign to the JobObject before resuming the initial thread so descendants cannot escape termination.
    if (job.h != nullptr && !AssignProcessToJobObject(job.h, proc_handle.h)) {
        aslog(1) << "ProfileGuided: AssignProcessToJobObject failed for exec_hook (Win32 error "
                 << GetLastError() << "); its descendants may outlive a timeout.\n";
    }
    ResumeThread(thread_handle.h);

    const DWORD timeout_ms =
        (timeout_sec > 0.0) ?
            static_cast<DWORD>(std::clamp(timeout_sec * 1000.0, 10.0, 3600000.0)) :
            INFINITE;

    if (WaitForSingleObject(proc_handle.h, timeout_ms) == WAIT_TIMEOUT) {
        if (job.h != nullptr) {
            TerminateJobObject(job.h, 1);
        }
        TerminateProcess(proc_handle.h, 1);
        WaitForSingleObject(proc_handle.h, 2000);
        *timed_out_out = true;
        return false;
    }

    DWORD code = 0;
    GetExitCodeProcess(proc_handle.h, &code);
    *exit_code_out = static_cast<int>(code);
    return true;
}

#else  // POSIX

// Child-side `fork()` entrypoint: isolates process group, redirects stdin from `/dev/null`, and execs `exec_hook` directly or via `/bin/sh`.
[[noreturn]] void exec_hook_child_process(const std::string &exec_hook,
                                          const std::string &bundle_dir,
                                          const std::string &result_file,
                                          const std::string &timeout_str,
                                          const std::string &sh_script,
                                          bool direct_exec) {
    setpgid(0, 0);
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        if (devnull > 2) {
            close(devnull);
        }
    }

    if (direct_exec) {
        char *argv_exec[] = {
            const_cast<char *>(exec_hook.c_str()),
            const_cast<char *>(bundle_dir.c_str()),
            const_cast<char *>(result_file.c_str()),
            const_cast<char *>(timeout_str.c_str()),
            nullptr,
        };
        execv(exec_hook.c_str(), argv_exec);
    }

    const char *sh_bin = "/bin/sh";
    const char *dash_c = "-c";
    const char *sh_name = "sh";
    char *argv_sh[] = {
        const_cast<char *>(sh_bin),
        const_cast<char *>(dash_c),
        const_cast<char *>(sh_script.c_str()),
        const_cast<char *>(sh_name),
        const_cast<char *>(bundle_dir.c_str()),
        const_cast<char *>(result_file.c_str()),
        const_cast<char *>(timeout_str.c_str()),
        nullptr,
    };
    execv(sh_bin, argv_sh);
    _exit(127);
}

// Spawns `exec_hook` in its own process group and polls up to `timeout_sec`, killing `-pid` on timeout.
bool invoke_hook_with_timeout(const std::string &exec_hook,
                              const std::string &bundle_dir,
                              const std::string &result_file,
                              const std::string &timeout_str,
                              double timeout_sec,
                              bool *timed_out_out,
                              int *exit_code_out,
                              std::string *spawn_err_out) {
    *timed_out_out = false;
    *exit_code_out = -1;

    const bool direct_exec = file_exists(exec_hook);
    const std::string sh_script = exec_hook + " \"$1\" \"$2\" \"$3\"";

    const pid_t pid = fork();
    if (pid < 0) {
        *spawn_err_out = std::string("fork() failed for exec_hook: ") + std::strerror(errno);
        return false;
    }
    if (pid == 0) {
        exec_hook_child_process(exec_hook, bundle_dir, result_file, timeout_str, sh_script, direct_exec);
    }

    const auto start = std::chrono::steady_clock::now();
    int status = 0;
    int sleep_ms = 2;

    while (true) {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno != EINTR)) {
            break;
        }

        if (timeout_sec > 0.0) {
            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (elapsed >= timeout_sec) {
                kill(-pid, SIGKILL);
                kill(pid, SIGKILL);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                }
                *timed_out_out = true;
                return false;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        if (sleep_ms < 10) {
            sleep_ms += 2;
        }
    }

    if (WIFEXITED(status)) {
        *exit_code_out = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        *exit_code_out = 128 + WTERMSIG(status);
    }
    return true;
}

#endif

// Cross-compiles `pipeline` under `candidate` into `bundle_dir/pgas_candidate.*` and writes `metadata.json`.
bool compile_remote_candidate_bundle(const Pipeline &pipeline,
                                     const ScheduleTree &candidate,
                                     const Target &target,
                                     bool collect_profile_counters,
                                     const Options &options,
                                     double timeout_sec,
                                     const std::string &bundle_dir,
                                     std::string *err_out) {
    const Target base_target = target.has_unknowns() ? get_target_from_environment() : target;
    const Target compile_target = collect_profile_counters ?
                                      base_target.with_feature(Target::Profile) :
                                      base_target.without_feature(Target::Profile)
                                          .without_feature(Target::ProfileByTimer);

    Pipeline cloned = clone_unscheduled_pipeline(pipeline);
    candidate.apply_to_pipeline(cloned, compile_target);

    const std::vector<Argument> args = cloned.infer_arguments();
    const std::string fn_name = "pgas_candidate";
    const std::string lib_prefix = (fs::path(bundle_dir) / fn_name).string();
    cloned.compile_to_static_library(lib_prefix, args, fn_name, compile_target);

    std::ostringstream meta;
    meta.imbue(std::locale::classic());
    meta << std::setprecision(9);
    meta << "{\n"
         << "  \"function_name\": \"" << json_escape(fn_name) << "\",\n"
         << "  \"library_prefix\": \"" << json_escape(fn_name) << "\",\n"
         << "  \"target\": \"" << json_escape(compile_target.to_string()) << "\",\n"
         << "  \"collect_profile_counters\": " << (collect_profile_counters ? "true" : "false") << ",\n"
         << "  \"warmup_runs\": " << options.warmup_runs << ",\n"
         << "  \"profile_runs\": " << options.profile_runs << ",\n"
         << "  \"memory_limit_bytes\": " << options.memory_limit_bytes << ",\n"
         << "  \"timeout_sec\": " << timeout_sec << "\n"
         << "}\n";

    const std::string meta_path = (fs::path(bundle_dir) / "metadata.json").string();
    if (!write_text_file(meta_path, meta.str())) {
        *err_out = "Failed to write metadata.json in " + bundle_dir;
        return false;
    }
    return true;
}

}  // namespace

CandidateRunResult evaluate_candidate_via_remote_hook(const Pipeline &pipeline,
                                                      const ScheduleTree &candidate,
                                                      const FuncGraphInfo &dag,
                                                      const Target &target,
                                                      const HardwareProfile &hw,
                                                      const Options &options,
                                                      bool collect_profile_counters,
                                                      double timeout_sec) {
    (void)dag;
    (void)hw;

    CandidateRunResult result;
    if (!pipeline.defined()) {
        result.error_message = "Pipeline is undefined";
        return result;
    }
    if (options.exec_hook.empty()) {
        result.error_message = "exec_hook is empty";
        return result;
    }

    try {
        ScopedTempDir temp_dir;
        ScopedParameterBindings param_guard(pipeline);

        if (!compile_remote_candidate_bundle(
                pipeline, candidate, target, collect_profile_counters,
                options, timeout_sec, temp_dir.path(), &result.error_message)) {
            return result;
        }

        const std::string result_file = (fs::path(temp_dir.path()) / "result.txt").string();
        std::ostringstream timeout_ss;
        timeout_ss.imbue(std::locale::classic());
        timeout_ss << std::fixed << std::setprecision(3) << (std::max)(0.0, timeout_sec);

        bool timed_out = false;
        int exit_code = -1;
        std::string spawn_err;
        const bool finished = invoke_hook_with_timeout(
            options.exec_hook, temp_dir.path(), result_file, timeout_ss.str(),
            timeout_sec, &timed_out, &exit_code, &spawn_err);

        if (timed_out) {
            result.timed_out = true;
            result.error_message = "Remote exec_hook timed out after " + timeout_ss.str() + " s";
            return result;
        }
        if (!finished) {
            result.error_message = spawn_err.empty() ? "Failed to invoke remote exec_hook" : spawn_err;
            return result;
        }

        std::string res_text;
        if (read_text_file(result_file, &res_text) && !res_text.empty()) {
            return CandidateRunResult::deserialize_text(res_text);
        }

        result.error_message = "Remote exec_hook exited with code " + std::to_string(exit_code) +
                               " without producing result file";
        return result;
    } catch (const Halide::Error &e) {
        result.error_message = e.what();
        return result;
    } catch (const std::exception &e) {
        result.error_message = e.what();
        return result;
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
