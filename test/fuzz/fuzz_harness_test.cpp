#include "fuzz_helpers.h"
#include "fuzz_stats.h"
#include "halide_fuzz_main.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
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
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

constexpr uint64_t kMasterSeed = 42;
constexpr int kFailIter = 2;

std::string g_mode;
int g_iter = 0;

int test_fuzz_body(Halide::FuzzingContext &fuzz) {
    (void)fuzz.ConsumeIntegral<uint64_t>();
    Halide::FuzzStats::instance().count("custom.checked");
    Halide::FuzzStats::instance().observe_value("custom.iter", g_iter);

    int iter = g_iter++;
    if (g_mode == "pass" || g_mode == "stats") {
        return 0;
    }
    if (iter != kFailIter) {
        return 0;
    }

    if (g_mode == "return1") {
        return 1;
    }
    if (g_mode == "exit1") {
        std::exit(1);
    }
    if (g_mode == "exception") {
        throw std::runtime_error("simulated uncaught exception");
    }
    if (g_mode == "abort") {
        std::abort();
    }
    if (g_mode == "sigill") {
#if defined(__aarch64__) || defined(_M_ARM64)
        asm volatile("udf #0");
#elif defined(__x86_64__) || defined(__i386__)
        asm volatile("ud2");
#else
        std::raise(SIGILL);
#endif
        std::raise(SIGILL);
    }
    if (g_mode == "sigfpe") {
        volatile int zero = 0;
        volatile int one = 1;
        volatile int res = one / zero;
        (void)res;
        // On architectures where integer division by zero does not trap
        // (e.g. AArch64), raise SIGFPE explicitly so the signal handler is
        // still exercised.
        std::raise(SIGFPE);
    }
    if (g_mode == "sigsegv") {
        volatile int *null_ptr = nullptr;
        *null_ptr = 42;
    }
    if (g_mode == "hang") {
        std::this_thread::sleep_for(std::chrono::seconds(10));
    }
    return 0;
}

struct ChildResult {
    int exit_code = 0;
    bool crashed = false;
    std::string stderr_output;
};

ChildResult run_child(const char *exe, const std::string &mode, const std::vector<std::string> &args) {
    ChildResult res;
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE read_pipe = nullptr, write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        std::cerr << "CreatePipe failed\n";
        std::exit(1);
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdError = write_pipe;
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    std::string cmd = std::string("\"") + exe + "\"";
    for (const std::string &a : args) {
        cmd += " " + a;
    }

    SetEnvironmentVariableA("HL_FUZZ_HARNESS_TEST_MODE", mode.c_str());
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        std::cerr << "CreateProcessA failed\n";
        std::exit(1);
    }
    SetEnvironmentVariableA("HL_FUZZ_HARNESS_TEST_MODE", nullptr);
    CloseHandle(write_pipe);

    char buf[1024];
    DWORD nread = 0;
    while (ReadFile(read_pipe, buf, sizeof(buf), &nread, nullptr) && nread > 0) {
        res.stderr_output.append(buf, nread);
    }
    CloseHandle(read_pipe);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    res.exit_code = static_cast<int>(code);
    res.crashed = (code != 0);
#else
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        perror("pipe");
        std::exit(1);
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        std::exit(1);
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        setenv("HL_FUZZ_HARNESS_TEST_MODE", mode.c_str(), 1);
        std::vector<char *> argv;
        argv.push_back(const_cast<char *>(exe));
        for (const std::string &a : args) {
            argv.push_back(const_cast<char *>(a.c_str()));
        }
        argv.push_back(nullptr);
        execv(exe, argv.data());
        _exit(127);
    }

    close(pipefd[1]);
    char buf[1024];
    ssize_t nread = 0;
    while ((nread = read(pipefd[0], buf, sizeof(buf))) > 0) {
        res.stderr_output.append(buf, static_cast<size_t>(nread));
    }
    close(pipefd[0]);

    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
        res.crashed = false;
    } else if (WIFSIGNALED(status)) {
        res.exit_code = 128 + WTERMSIG(status);
        res.crashed = true;
    }
#endif
    return res;
}

bool contains(const std::string &haystack, const std::string &needle) {
    return haystack.find(needle) != std::string::npos;
}

}  // namespace

int main(int argc, char **argv) {
    if (const char *mode = std::getenv("HL_FUZZ_HARNESS_TEST_MODE")) {
        g_mode = mode;
#ifdef _WIN32
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
        return Halide::fuzz_main(argc, argv, test_fuzz_body);
    }

    // Compute the exact expected seed for iteration kFailIter from kMasterSeed.
    Halide::FuzzingContext::RandomEngine expected_gen{kMasterSeed};
    uint64_t expected_seed = 0;
    for (int i = 0; i <= kFailIter; i++) {
        expected_seed = expected_gen();
    }
    const std::string expected_master = "Master seed: " + std::to_string(kMasterSeed);
    const std::string expected_failing = "Failing seed: " + std::to_string(expected_seed);

    const std::vector<std::string> base_args = {
        "-master-seed=" + std::to_string(kMasterSeed),
        "-runs=5",
    };

    // 1. Deterministic master-seed replay & -verbose check.
    {
        auto args = base_args;
        args.push_back("-verbose");
        ChildResult r1 = run_child(argv[0], "pass", args);
        ChildResult r2 = run_child(argv[0], "pass", args);
        if (r1.exit_code != 0 || r1.crashed || r1.stderr_output != r2.stderr_output ||
            !contains(r1.stderr_output, expected_master) ||
            !contains(r1.stderr_output, "Seed: " + std::to_string(expected_seed))) {
            std::cerr << "Deterministic master-seed replay failed:\n"
                      << r1.stderr_output << "\n";
            return 1;
        }
    }

    // 2. -stats reporting check (human-readable & JSON).
    {
        auto args = base_args;
        args.push_back("-stats");
        ChildResult r = run_child(argv[0], "stats", args);
        if (r.exit_code != 0 ||
            !contains(r.stderr_output, "=== Fuzz Stats ===") ||
            !contains(r.stderr_output, "custom.checked") ||
            !contains(r.stderr_output, "custom.iter")) {
            std::cerr << "-stats test failed:\n"
                      << r.stderr_output << "\n";
            return 1;
        }

        auto jargs = base_args;
        jargs.push_back("-stats=json");
        ChildResult jr = run_child(argv[0], "stats", jargs);
        if (jr.exit_code != 0 ||
            !contains(jr.stderr_output, "\"iterations\": 5") ||
            !contains(jr.stderr_output, "\"custom.checked\": 5")) {
            std::cerr << "-stats=json test failed:\n"
                      << jr.stderr_output << "\n";
            return 1;
        }
    }

    // 3. Failure modes: every mode must exit non-zero and report both
    // Master seed and the exact Failing seed on stderr.
    struct FailureCase {
        const char *mode;
        const char *expected_reason;
        bool extra_timeout;
    };
    const FailureCase cases[] = {
        {"return1", "non-zero return", false},
        {"exit1", "exit", false},
        {"exception", "uncaught exception", false},
        {"abort", "SIGABRT", false},
        {"sigill", nullptr, false},
        {"sigfpe", nullptr, false},
        {"sigsegv", nullptr, false},
        {"hang", "timeout", true},
    };

    for (const auto &tc : cases) {
        auto args = base_args;
        if (tc.extra_timeout) {
            args.push_back("-timeout=1");
        }
        ChildResult r = run_child(argv[0], tc.mode, args);
        if (r.exit_code == 0 && !r.crashed) {
            std::cerr << "Mode '" << tc.mode << "' unexpectedly exited 0!\n"
                      << r.stderr_output << "\n";
            return 1;
        }
        if (!contains(r.stderr_output, expected_master)) {
            std::cerr << "Mode '" << tc.mode << "' missing '" << expected_master << "':\n"
                      << r.stderr_output << "\n";
            return 1;
        }
        if (!contains(r.stderr_output, expected_failing)) {
            std::cerr << "Mode '" << tc.mode << "' missing '" << expected_failing << "':\n"
                      << r.stderr_output << "\n";
            return 1;
        }
        if (tc.expected_reason && !contains(r.stderr_output, tc.expected_reason)) {
            std::cerr << "Mode '" << tc.mode << "' missing reason '" << tc.expected_reason << "':\n"
                      << r.stderr_output << "\n";
            return 1;
        }
    }

    std::cout << "Success!\n";
    return 0;
}
