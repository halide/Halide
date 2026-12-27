#include "halide_fuzz_main.h"
#include "fuzz_helpers.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

namespace {

using Clock = std::chrono::steady_clock;

class IterationWatchdog {
    int timeout_sec = 0;
    std::mutex mtx;
    std::condition_variable cv;
    bool done = false;
    bool active = false;
    Clock::time_point deadline;
    Halide::FuzzingContext::SeedType current_seed = 0;
    std::thread worker;

public:
    explicit IterationWatchdog(int timeout_sec)
        : timeout_sec(timeout_sec) {
        if (timeout_sec > 0) {
            worker = std::thread([this]() { run(); });
        }
    }

    ~IterationWatchdog() {
        if (worker.joinable()) {
            {
                std::lock_guard<std::mutex> lock(mtx);
                done = true;
            }
            cv.notify_all();
            worker.join();
        }
    }

    IterationWatchdog(const IterationWatchdog &) = delete;
    IterationWatchdog &operator=(const IterationWatchdog &) = delete;

    void arm(Halide::FuzzingContext::SeedType seed) {
        if (timeout_sec <= 0) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mtx);
            current_seed = seed;
            deadline = Clock::now() + std::chrono::seconds(timeout_sec);
            active = true;
        }
        cv.notify_all();
    }

    void disarm() {
        if (timeout_sec <= 0) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mtx);
            active = false;
        }
        cv.notify_all();
    }

private:
    void run() {
        std::unique_lock<std::mutex> lock(mtx);
        while (!done) {
            cv.wait(lock, [this]() { return done || active; });
            while (!done && active) {
                if (cv.wait_until(lock, deadline) == std::cv_status::timeout &&
                    !done && active && Clock::now() >= deadline) {
                    std::cerr << "Error: fuzz iteration timed out after " << timeout_sec
                              << "s (Seed: " << current_seed << ")\n"
                              << std::flush;
                    std::_Exit(1);
                }
            }
        }
    }
};

template<typename T>
T initialize_rng() {
    constexpr auto kStateWords = T::state_size * sizeof(typename T::result_type) / sizeof(uint32_t);
    std::vector<uint32_t> random(kStateWords);
    std::generate(random.begin(), random.end(), std::random_device{});
    std::seed_seq seed_seq(random.begin(), random.end());
    return T{seed_seq};
}

void print_usage(const char *argv0) {
    std::cerr
        << "Usage: " << argv0 << " [options] [seed]\n"
        << "\n"
        << "Options:\n"
        << "  -runs=N             Number of fuzz iterations (default: 10000)\n"
        << "  -timeout=N          Fail if a single iteration exceeds N seconds (0 = unlimited)\n"
        << "  -max_total_time=N   Stop after N seconds (0 = unlimited)\n"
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

}  // namespace

namespace Halide {

int fuzz_main(int argc, char **argv, FuzzFunction main_fn) {
    int runs = 10000;
    int timeout_sec = 0;
    int max_total_time = 0;
    FuzzingContext::SeedType explicit_seed = 0;
    bool has_explicit_seed = false;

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

    IterationWatchdog watchdog(timeout_sec);

    if (has_explicit_seed) {
        // Single run with the given seed.
        std::cerr << "Seed: " << explicit_seed << "\n"
                  << std::flush;
        FuzzingContext ctx{explicit_seed};
        watchdog.arm(explicit_seed);
        int result = main_fn(ctx);
        watchdog.disarm();
        return result;
    }

    auto seed_generator = initialize_rng<FuzzingContext::RandomEngine>();

    const auto start = Clock::now();

    for (int i = 0; i < runs; i++) {
        if (max_total_time > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start).count();
            if (elapsed >= max_total_time) {
                std::cerr << "Reached -max_total_time=" << max_total_time << "s after " << i << " iterations.\n";
                break;
            }
        }
        auto seed = seed_generator();
        std::cerr << "Seed: " << seed << "\n"
                  << std::flush;
        FuzzingContext ctx{seed};
        watchdog.arm(seed);
        int result = main_fn(ctx);
        watchdog.disarm();
        if (result != 0) {
            return result;
        }
    }

    return 0;
}

}  // namespace Halide
