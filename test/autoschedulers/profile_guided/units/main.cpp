// Runs the PGAS unit tests and reports every failure.
//
//   profile_guided_test_units [--host-perf] [name-substring ...]
//
// Without --host-perf, runs every test except the host measurements; with it, runs only those.
// Name substrings select the tests to run.

#include "pgas_test_util.h"

#include <algorithm>
#include <exception>
#include <string>
#include <tuple>
#include <vector>

int main(int argc, char **argv) {
    bool host_perf = false;
    std::vector<std::string> filters;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--host-perf") {
            host_perf = true;
        } else {
            filters.push_back(arg);
        }
    }

    std::vector<pgas_test::UnitTest> tests = pgas_test::registry();
    std::sort(tests.begin(), tests.end(), [](const auto &a, const auto &b) {
        return std::make_tuple(std::string(a.file), a.line) < std::make_tuple(std::string(b.file), b.line);
    });

    int ran = 0;
    std::vector<std::string> failed;
    for (const pgas_test::UnitTest &t : tests) {
        const std::string name = t.name;
        const bool selected = filters.empty() ||
                              std::any_of(filters.begin(), filters.end(), [&](const std::string &f) {
                                  return name.find(f) != std::string::npos;
                              });
        if (t.host_perf != host_perf || !selected) {
            continue;
        }
        ++ran;
        std::cout << "[RUN] " << name << std::endl;
        bool ok = false;
        try {
            ok = t.fn();
        } catch (const Halide::Error &e) {
            std::cerr << "Halide error: " << e.what() << "\n";
        } catch (const std::exception &e) {
            std::cerr << "Unhandled exception: " << e.what() << "\n";
        }
        if (!ok) {
            std::cerr << "[FAIL] " << name << "\n";
            failed.push_back(name);
        }
    }

    if (ran == 0) {
        std::cerr << "No tests matched.\n";
        return 1;
    }
    if (!failed.empty()) {
        std::cerr << failed.size() << " of " << ran << " tests failed:\n";
        for (const std::string &name : failed) {
            std::cerr << "  " << name << "\n";
        }
        return 1;
    }
    std::cout << ran << " tests passed.\nSuccess!\n";
    return 0;
}
