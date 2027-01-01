#include "halide_fuzz_main.h"
#include "fuzz_helpers.h"
#include "fuzz_stats.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

int64_t steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               Clock::now().time_since_epoch())
        .count();
}

// Async-signal-safe, unbuffered write to stderr. Bypasses C/C++ stdio buffers
// so output survives signals, abort(), _Exit(), and Windows GPU driver
// LdrShutdownProcess failures during DLL_PROCESS_DETACH.
void write_stderr_raw(const char *buf, size_t len) {
    while (len > 0) {
#ifdef _WIN32
        int written = _write(2, buf, static_cast<unsigned int>(len));
#else
        ssize_t written = ::write(STDERR_FILENO, buf, len);
#endif
        if (written <= 0) {
            break;
        }
        buf += written;
        len -= static_cast<size_t>(written);
    }
}

void append_str(char *&p, const char *end, const char *s) {
    while (*s != '\0' && p < end) {
        *p++ = *s++;
    }
}

void append_u64(char *&p, const char *end, uint64_t v) {
    char tmp[24];
    int n = 0;
    do {
        tmp[n++] = static_cast<char>('0' + (v % 10));
        v /= 10;
    } while (v > 0);
    while (n > 0 && p < end) {
        *p++ = tmp[--n];
    }
}

void write_seed_line(const char *prefix, uint64_t seed) {
    char buf[96];
    char *p = buf;
    const char *end = buf + sizeof(buf);
    append_str(p, end, prefix);
    append_u64(p, end, seed);
    append_str(p, end, "\n");
    write_stderr_raw(buf, static_cast<size_t>(p - buf));
}

// Atomic crash-reporting state shared with signal/exception/atexit/watchdog handlers.
std::atomic<bool> g_in_iteration{false};
std::atomic<bool> g_has_master_seed{false};
std::atomic<uint64_t> g_master_seed{0};
std::atomic<uint64_t> g_current_seed{0};
std::atomic<uint64_t> g_current_iter{0};
std::atomic<bool> g_seed_reported{false};

void report_failing_seed_raw(const char *reason) {
    if (g_seed_reported.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    char buf[256];
    char *p = buf;
    const char *end = buf + sizeof(buf);
    append_str(p, end, "Failing seed: ");
    append_u64(p, end, g_current_seed.load(std::memory_order_acquire));
    append_str(p, end, " (reason: ");
    append_str(p, end, reason);
    if (g_has_master_seed.load(std::memory_order_acquire)) {
        append_str(p, end, ", iteration: ");
        append_u64(p, end, g_current_iter.load(std::memory_order_acquire));
        append_str(p, end, ", master seed: ");
        append_u64(p, end, g_master_seed.load(std::memory_order_acquire));
    }
    append_str(p, end, ")\n");
    write_stderr_raw(buf, static_cast<size_t>(p - buf));
}

const char *signal_reason(int sig) {
    switch (sig) {
    case SIGABRT:
        return "SIGABRT";
    case SIGSEGV:
        return "SIGSEGV";
    case SIGFPE:
        return "SIGFPE";
    case SIGILL:
        return "SIGILL";
#ifdef SIGBUS
    case SIGBUS:
        return "SIGBUS";
#endif
#ifdef SIGTRAP
    case SIGTRAP:
        return "SIGTRAP";
#endif
    default:
        return "signal";
    }
}

void crash_signal_handler(int sig) {
    if (g_in_iteration.load(std::memory_order_acquire)) {
        report_failing_seed_raw(signal_reason(sig));
    }
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

void atexit_seed_handler() {
    if (g_in_iteration.load(std::memory_order_acquire)) {
        report_failing_seed_raw("exit");
    }
}

std::terminate_handler g_prev_terminate = nullptr;

void terminate_seed_handler() {
    if (g_in_iteration.load(std::memory_order_acquire)) {
        report_failing_seed_raw("terminate");
    }
    if (g_prev_terminate) {
        g_prev_terminate();
    }
    std::abort();
}

#ifdef _WIN32
LONG WINAPI windows_exception_seed_handler(EXCEPTION_POINTERS *info) {
    if (g_in_iteration.load(std::memory_order_acquire)) {
        const char *reason = "Windows structured exception";
        if (info && info->ExceptionRecord) {
            switch (info->ExceptionRecord->ExceptionCode) {
            case EXCEPTION_ACCESS_VIOLATION:
                reason = "EXCEPTION_ACCESS_VIOLATION";
                break;
            case EXCEPTION_ILLEGAL_INSTRUCTION:
                reason = "EXCEPTION_ILLEGAL_INSTRUCTION";
                break;
            case EXCEPTION_INT_DIVIDE_BY_ZERO:
                reason = "EXCEPTION_INT_DIVIDE_BY_ZERO";
                break;
            case EXCEPTION_STACK_OVERFLOW:
                reason = "EXCEPTION_STACK_OVERFLOW";
                break;
            default:
                break;
            }
        }
        report_failing_seed_raw(reason);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

void install_crash_handlers() {
    static std::once_flag once;
    std::call_once(once, []() {
        std::atexit(atexit_seed_handler);
        g_prev_terminate = std::set_terminate(terminate_seed_handler);

#ifdef _WIN32
        SetUnhandledExceptionFilter(windows_exception_seed_handler);
        std::signal(SIGABRT, crash_signal_handler);
        std::signal(SIGSEGV, crash_signal_handler);
        std::signal(SIGFPE, crash_signal_handler);
        std::signal(SIGILL, crash_signal_handler);
#else
        struct sigaction sa{};
        sa.sa_handler = crash_signal_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESETHAND | SA_NODEFER;
        const int sigs[] = {
            SIGABRT,
            SIGSEGV,
            SIGFPE,
            SIGILL,
#ifdef SIGBUS
            SIGBUS,
#endif
#ifdef SIGTRAP
            SIGTRAP,
#endif
        };
        for (int sig : sigs) {
            sigaction(sig, &sa, nullptr);
        }
#endif
    });
}

// Lock-free on the hot path: arm() and disarm() perform a single atomic store
// with zero mutex or condition-variable traffic per iteration.
class IterationWatchdog {
    int64_t timeout_ns = 0;
    std::atomic<int64_t> deadline_ns{0};
    std::atomic<bool> stop{false};
    std::mutex stop_mtx;
    std::condition_variable stop_cv;
    std::thread worker;

public:
    explicit IterationWatchdog(int timeout_sec)
        : timeout_ns(static_cast<int64_t>(timeout_sec) * 1000000000LL) {
        if (timeout_ns > 0) {
            worker = std::thread([this]() { run(); });
        }
    }

    ~IterationWatchdog() {
        if (worker.joinable()) {
            {
                std::lock_guard<std::mutex> lock(stop_mtx);
                stop.store(true, std::memory_order_release);
            }
            stop_cv.notify_all();
            worker.join();
        }
    }

    IterationWatchdog(const IterationWatchdog &) = delete;
    IterationWatchdog &operator=(const IterationWatchdog &) = delete;

    void arm() {
        if (timeout_ns > 0) {
            deadline_ns.store(steady_now_ns() + timeout_ns, std::memory_order_release);
        }
    }

    void disarm() {
        if (timeout_ns > 0) {
            deadline_ns.store(0, std::memory_order_release);
        }
    }

private:
    void run() {
        std::unique_lock<std::mutex> lock(stop_mtx);
        while (!stop.load(std::memory_order_acquire)) {
            stop_cv.wait_for(lock, std::chrono::milliseconds(50),
                             [this]() { return stop.load(std::memory_order_acquire); });
            if (stop.load(std::memory_order_acquire)) {
                break;
            }
            int64_t deadline = deadline_ns.load(std::memory_order_acquire);
            if (deadline > 0 && steady_now_ns() >= deadline) {
                report_failing_seed_raw("timeout");
                std::_Exit(1);
            }
        }
    }
};

uint64_t generate_master_seed() {
    std::random_device rd;
    uint64_t hi = static_cast<uint64_t>(rd());
    uint64_t lo = static_cast<uint64_t>(rd());
    return (hi << 32) ^ lo;
}

void print_usage(const char *argv0) {
    std::cerr
        << "Usage: " << argv0 << " [options] [seed]\n"
        << "\n"
        << "Options:\n"
        << "  -runs=N             Number of fuzz iterations (default: 10000)\n"
        << "  -timeout=N          Fail if a single iteration exceeds N seconds (0 = unlimited)\n"
        << "  -max_total_time=N   Stop after N seconds (0 = unlimited)\n"
        << "  -master-seed=M      Replay the deterministic seed sequence starting from master seed M\n"
        << "  -verbose            Print the seed before every iteration\n"
        << "  -stats[=json]       Print distribution and throughput stats on exit\n"
        << "  -help               Print this help message and exit\n"
        << "\n"
        << "If a single non-option argument is given, it is used as the RNG seed.\n"
        << "Options may use '-' or '--' prefixes.\n";
}

// Strip one or two leading dashes from arg. Returns nullptr if arg doesn't
// start with '-'.
const char *strip_dashes(const char *arg) {
    if (arg[0] != '-') {
        return nullptr;
    }
    arg++;
    if (arg[0] == '-') {
        arg++;
    }
    return arg;
}

// Try to parse "key=N" where key matches `name`. On match, stores the parsed
// positive integer in *out and returns true. On parse error, prints a message
// and exits. Returns false if `body` doesn't start with `name=`.
bool parse_positive_int_flag(const char *body, const char *name, int *out) {
    size_t len = strlen(name);
    if (strncmp(body, name, len) != 0 || body[len] != '=') {
        return false;
    }
    const char *val = body + len + 1;
    int n = 0;
    std::istringstream iss(val);
    if (!(iss >> n) || !iss.eof() || n <= 0) {
        std::cerr << "Error: -" << name << " requires a strictly positive integer, got '" << val << "'\n\n";
        print_usage("fuzz_test");
        exit(1);
    }
    *out = n;
    return true;
}

bool parse_u64_flag(const char *body, const char *name, uint64_t *out) {
    size_t len = strlen(name);
    if (strncmp(body, name, len) != 0 || body[len] != '=') {
        return false;
    }
    const char *val = body + len + 1;
    uint64_t n = 0;
    std::istringstream iss(val);
    if (val[0] == '-' || !(iss >> n) || !iss.eof()) {
        std::cerr << "Error: -" << name << " requires a non-negative integer, got '" << val << "'\n\n";
        print_usage("fuzz_test");
        exit(1);
    }
    *out = n;
    return true;
}

}  // namespace

namespace Halide {

int fuzz_main(int argc, char **argv, FuzzFunction main_fn) {
    int runs = 10000;
    int timeout_sec = 0;
    int max_total_time = 0;
    bool verbose = false;
    bool stats_enabled = false;
    bool stats_json = false;
    FuzzingContext::SeedType explicit_seed = 0;
    bool has_explicit_seed = false;
    uint64_t master_seed = 0;
    bool has_explicit_master_seed = false;

    // First pass: check for -help anywhere.
    for (int i = 1; i < argc; i++) {
        const char *body = strip_dashes(argv[i]);
        if (body && strcmp(body, "help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
    }

    // Second pass: parse all arguments.
    for (int i = 1; i < argc; i++) {
        if (const char *body = strip_dashes(argv[i])) {
            if (parse_positive_int_flag(body, "runs", &runs)) {
                continue;
            }
            if (parse_positive_int_flag(body, "timeout", &timeout_sec)) {
                continue;
            }
            if (parse_positive_int_flag(body, "max_total_time", &max_total_time)) {
                continue;
            }
            if (parse_u64_flag(body, "master-seed", &master_seed)) {
                has_explicit_master_seed = true;
                continue;
            }
            if (strcmp(body, "verbose") == 0) {
                verbose = true;
                continue;
            }
            if (strcmp(body, "stats") == 0) {
                stats_enabled = true;
                stats_json = false;
                continue;
            }
            if (strcmp(body, "stats=json") == 0) {
                stats_enabled = true;
                stats_json = true;
                continue;
            }
            std::cerr << "Error: unknown option '" << argv[i] << "'\n\n";
            print_usage(argv[0]);
            return 1;
        }

        // Positional argument: must be the only one and must be a seed.
        if (has_explicit_seed) {
            std::cerr << "Error: unexpected extra argument '" << argv[i] << "'\n\n";
            print_usage(argv[0]);
            return 1;
        }
        std::istringstream iss(argv[i]);
        if (argv[i][0] == '-' || !(iss >> explicit_seed) || !iss.eof()) {
            std::cerr << "Error: seed must be a non-negative integer, got '" << argv[i] << "'\n\n";
            print_usage(argv[0]);
            return 1;
        }
        has_explicit_seed = true;
    }

    install_crash_handlers();

    FuzzStats &stats = FuzzStats::instance();
    stats.reset();
    stats.set_enabled(stats_enabled, stats_json);

    g_seed_reported.store(false, std::memory_order_release);

    IterationWatchdog watchdog(timeout_sec);

    auto run_one = [&](FuzzingContext::SeedType seed, uint64_t iter) -> int {
        g_current_seed.store(seed, std::memory_order_release);
        g_current_iter.store(iter, std::memory_order_release);
        g_in_iteration.store(true, std::memory_order_release);

        if (verbose) {
            write_seed_line("Seed: ", seed);
        }

        const int64_t iter_start = stats_enabled ? steady_now_ns() : 0;
        FuzzingContext ctx{seed};
        watchdog.arm();
        int result = 0;
        try {
            result = main_fn(ctx);
        } catch (...) {
            watchdog.disarm();
            report_failing_seed_raw("uncaught exception");
            g_in_iteration.store(false, std::memory_order_release);
            throw;
        }
        watchdog.disarm();
        g_in_iteration.store(false, std::memory_order_release);

        if (stats_enabled) {
            const uint64_t elapsed = static_cast<uint64_t>(std::max<int64_t>(0, steady_now_ns() - iter_start));
            stats.record_iteration(elapsed, 0, false);
        }

        if (result != 0) {
            report_failing_seed_raw("non-zero return");
        }
        return result;
    };

    if (has_explicit_seed) {
        g_has_master_seed.store(false, std::memory_order_release);
        write_seed_line("Seed: ", explicit_seed);
        int result = run_one(explicit_seed, 0);
        if (stats_enabled) {
            stats.report(std::cerr);
        }
        return result;
    }

    if (!has_explicit_master_seed) {
        master_seed = generate_master_seed();
    }
    g_master_seed.store(master_seed, std::memory_order_release);
    g_has_master_seed.store(true, std::memory_order_release);
    write_seed_line("Master seed: ", master_seed);

    FuzzingContext::RandomEngine seed_generator{master_seed};

    const auto start = Clock::now();
    int exit_code = 0;

    for (int i = 0; i < runs; i++) {
        if (max_total_time > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start).count();
            if (elapsed >= max_total_time) {
                std::cerr << "Reached -max_total_time=" << max_total_time << "s after " << i << " iterations.\n";
                break;
            }
        }
        auto seed = seed_generator();
        exit_code = run_one(seed, static_cast<uint64_t>(i));
        if (exit_code != 0) {
            break;
        }
    }

    if (stats_enabled) {
        stats.report(std::cerr);
    }
    return exit_code;
}

}  // namespace Halide
