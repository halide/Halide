#ifndef PGAS_TEST_UTIL_H
#define PGAS_TEST_UTIL_H

// Shared harness for the PGAS unit tests: checks, test registration, and fixtures.
//
// Halide makes Func names unique with counters shared between names, so a Func's name depends on
// which other tests ran first. Look Funcs up by `f.name()`, not by the string passed to `Func(...)`.

#include "analysis/Analyzer.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"
#include "synthesis/Legalize.h"

#include "Halide.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Halide;
using namespace Halide::Internal::Autoscheduler::ProfileGuided;

namespace pgas_test {

struct UnitTest {
    const char *name;
    bool (*fn)();
    const char *file;
    int line;
    // Tests that measure the host run on their own (`--host-perf`), so other load can't skew them.
    bool host_perf;
};

inline std::vector<UnitTest> &registry() {
    static std::vector<UnitTest> tests;
    return tests;
}

struct Registrar {
    Registrar(const char *name, bool (*fn)(), const char *file, int line, bool host_perf) {
        registry().push_back({name, fn, file, line, host_perf});
    }
};

// Like `haystack.find(needle) != npos`, but prints both strings when the needle is missing.
inline bool contains(const std::string &haystack, const std::string &needle) {
    if (haystack.find(needle) != std::string::npos) {
        return true;
    }
    std::cerr << "  expected to find: \"" << needle << "\"\n  in: \"" << haystack << "\"\n";
    return false;
}

// Whether `actual` is the name Halide gave a `Func(base)`. `unique_name` keeps `base` only while
// its hash bucket's counter is zero; once any earlier name in the process has landed in the same
// bucket, the Func is named `base$N` instead.
inline bool is_func_named(const std::string &actual, const std::string &base) {
    if (actual == base) {
        return true;
    }
    if (actual.size() <= base.size() + 1 || actual.compare(0, base.size(), base) != 0 ||
        actual[base.size()] != '$') {
        return false;
    }
    return std::all_of(actual.begin() + base.size() + 1, actual.end(),
                       [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; });
}

// `tree.find_func` / `dag.find_node` by the name a test passed to `Func(base)`.
inline FuncScheduleSpec *find_func_named(ScheduleTree &tree, const std::string &base) {
    for (FuncScheduleSpec &f : tree.funcs) {
        if (is_func_named(f.func_name, base)) {
            return &f;
        }
    }
    return nullptr;
}
inline const FuncScheduleSpec *find_func_named(const ScheduleTree &tree, const std::string &base) {
    return find_func_named(const_cast<ScheduleTree &>(tree), base);
}
inline const FuncNode *find_node_named(const FuncGraphInfo &dag, const std::string &base) {
    for (const FuncNode &n : dag.nodes) {
        if (is_func_named(n.name, base)) {
            return &n;
        }
    }
    return nullptr;
}

// Loads a HardwareProfile JSON from src/autoschedulers/profile_guided/targets or golden/hw.
inline HardwareProfile load_hw_profile(const std::string &file_name) {
    const std::filesystem::path in_targets = std::filesystem::path(PGAS_SOURCE_DIR) / "targets" / file_name;
    const std::filesystem::path in_golden = std::filesystem::path(PGAS_GOLDEN_DIR) / "hw" / file_name;
    return HardwareProfile::load_from_json_file(
        (std::filesystem::exists(in_targets) ? in_targets : in_golden).string());
}

// A fixed x86-64 AVX2 CPU for tests that analyze or enumerate schedules without running them, so
// their results don't depend on the host.
inline Target fixed_cpu_target() {
    return Target("x86-64-linux-avx2-fma-f16c-sse41");
}

inline HardwareProfile fixed_cpu_hw() {
    return load_hw_profile("x86_64_linux_avx2.json");
}

// A hand-written arm64 profile with a GPU, in HardwareProfile JSON.
inline std::string arm64_spec_profile_json() {
    return R"({
        "arch_family": "arm64",
        "core_topology": {
            "performance_cores": 8,
            "efficiency_cores": 4,
            "smt_threads_per_core": 1,
            "scheduler_policy": "p_cores_only"
        },
        "simd": {
            "vector_bits": 128,
            "fp16_native": true,
            "dot_product_i8": true,
            "num_vector_registers": 32
        },
        "cache_hierarchy": {
            "l1d_bytes_per_core": 131072,
            "l2_bytes_per_core": 16777216,
            "l2_shared_across_cluster": true,
            "slc_or_l3_bytes": 33554432,
            "cache_line_bytes": 128,
            "tlb_entries": 2048,
            "page_size_bytes": 16384
        },
        "memory_system": {
            "sustained_dram_bw_gbps": 200.0,
            "peak_fp32_gflops": 3200.0
        },
        "gpu": {
            "present": true,
            "compute_units": 16,
            "warp_or_simdgroup_width": 32,
            "max_threads_per_threadgroup": 1024,
            "threadgroup_memory_bytes": 32768
        }
    })";
}

// A schedule that computes every Func at root with its safe default loop nest.
inline ScheduleTree safe_root_schedule(const FuncGraphInfo &dag, const Target &target, const HardwareProfile &hw) {
    ScheduleTree tree;
    tree.funcs.resize(dag.nodes.size());
    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        tree.funcs[i] = build_safe_root_func_spec(dag.nodes[i], nullptr, target, hw);
    }
    return tree;
}

}  // namespace pgas_test

using pgas_test::arm64_spec_profile_json;
using pgas_test::contains;
using pgas_test::fixed_cpu_hw;
using pgas_test::fixed_cpu_target;
using pgas_test::load_hw_profile;
using pgas_test::safe_root_schedule;

#define PGAS_CHECK(cond)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " \
                      << #cond << "\n";                                            \
            return false;                                                          \
        }                                                                          \
    } while (0)

#define PGAS_DEFINE_TEST(name, host_perf)                                                    \
    bool name();                                                                             \
    const pgas_test::Registrar name##_registrar(#name, name, __FILE__, __LINE__, host_perf); \
    bool name()

// Defines and registers `bool name()`, which returns false (via PGAS_CHECK) on failure.
#define PGAS_TEST(name) PGAS_DEFINE_TEST(name, false)
#define PGAS_HOST_PERF_TEST(name) PGAS_DEFINE_TEST(name, true)

#endif  // PGAS_TEST_UTIL_H
