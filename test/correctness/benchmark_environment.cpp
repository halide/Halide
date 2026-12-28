#include "halide_benchmark.h"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

bool set_env(const char *name, const char *value) {
#ifdef _WIN32
    return _putenv_s(name, value) == 0;
#else
    return setenv(name, value, 1) == 0;
#endif
}

}  // namespace

int main() {
    using Halide::Tools::BenchmarkConfig;

    if (!set_env("HL_BENCHMARK_MIN_TIME", "") ||
        !set_env("HL_BENCHMARK_MAX_TIME", "") ||
        !set_env("HL_BENCHMARK_MIN_ITERS", "")) {
        return 1;
    }

    BenchmarkConfig defaults;
    if (defaults.min_time != 0.125 || defaults.max_time != 0.5 || defaults.min_iters != 0) {
        return 1;
    }

    const std::string long_value = std::string(4096, '0') + "1.5";
    if (!set_env("HL_BENCHMARK_MIN_TIME", long_value.c_str())) {
        return 1;
    }
    BenchmarkConfig derived;
    if (derived.min_time != 1.5 || derived.max_time != 6.0) {
        return 1;
    }

    if (!set_env("HL_BENCHMARK_MAX_TIME", "2.5") ||
        !set_env("HL_BENCHMARK_MIN_ITERS", "17")) {
        return 1;
    }
    BenchmarkConfig overridden;
    if (overridden.min_time != 1.5 || overridden.max_time != 2.5 || overridden.min_iters != 17) {
        return 1;
    }

    printf("Success!\n");
    return 0;
}
