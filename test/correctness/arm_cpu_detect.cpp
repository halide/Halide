#include "arm_cpu_detect.h"
#include "Halide.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

// Test the shared ARM host-CPU detection logic (used by both Target.cpp to
// compute the host target and by the runtime to answer
// halide_can_use_target_features). Because it is a pure function of what the
// platform reports, we can check the Linux, macOS and Windows paths for both
// ARM ABIs from whatever machine happens to be running the test.

namespace {

using namespace Halide::Internal::CpuDetect;

struct FakeOps {
    std::vector<halide_target_feature_t> features;

    void set_feature(halide_target_feature_t f) {
        features.push_back(f);
    }
};

struct FakeAuxvOps : FakeOps {
    using ArmDetectionSource = AuxvSource;

    uint64_t hwcap = 0;
    uint64_t hwcap2 = 0;

    uint64_t get_hwcap() {
        return hwcap;
    }

    uint64_t get_hwcap2() {
        return hwcap2;
    }
};

struct FakeSysctlOps : FakeOps {
    using ArmDetectionSource = SysctlSource;

    // This maps sysctl names to values; a name that isn't present fails the
    // lookup, like a sysctl that doesn't exist.
    std::vector<std::pair<std::string, int>> sysctls;
    std::vector<std::string> sysctls_queried;

    bool sysctl_get_int(const char *name, int *value) {
        sysctls_queried.push_back(name);
        for (const auto &s : sysctls) {
            if (s.first == name) {
                *value = s.second;
                return true;
            }
        }
        return false;
    }
};

struct FakeWindowsOps : FakeOps {
    using ArmDetectionSource = WindowsSource;

    // The feature codes IsProcessorFeaturePresent should answer yes to.
    std::vector<int> windows_features;

    bool processor_feature_present(int feature) {
        return std::find(windows_features.begin(), windows_features.end(), feature) !=
               windows_features.end();
    }
};

// Linux hwcap bits, spelled out here rather than reused from the header so that
// the test pins the actual ABI values.
constexpr uint64_t arm64_hwcap_asimdhp = 1ull << 10;
constexpr uint64_t arm64_hwcap_asimddp = 1ull << 20;
constexpr uint64_t arm64_hwcap_sve = 1ull << 22;
constexpr uint64_t arm64_hwcap2_sve2 = 1ull << 1;
constexpr uint64_t arm64_hwcap2_i8mm = 1ull << 13;
constexpr uint64_t arm64_hwcap2_sme2 = 1ull << 37;
constexpr uint64_t arm32_hwcap_asimdhp = 1ull << 23;
constexpr uint64_t arm32_hwcap_asimddp = 1ull << 24;
constexpr uint64_t arm32_hwcap_i8mm = 1ull << 27;

// Windows feature codes.
constexpr int pf_floating_point_emulated = 1;
constexpr int pf_arm_fmac = 27;
constexpr int pf_arm_v82_dp = 43;
constexpr int pf_arm_sve = 46;
constexpr int pf_arm_sve2 = 47;
constexpr int pf_arm_v82_i8mm = 66;
constexpr int pf_arm_sme2 = 71;

std::vector<int> sorted_features(const std::vector<halide_target_feature_t> &features) {
    std::vector<int> result;
    for (halide_target_feature_t f : features) {
        result.push_back((int)f);
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

std::string feature_names(const std::vector<int> &features) {
    std::string result;
    for (int f : features) {
        if (!result.empty()) {
            result += " ";
        }
        result += Halide::Target::feature_to_name((Halide::Target::Feature)f);
    }
    return result.empty() ? "(none)" : result;
}

template<typename Ops>
bool check(const char *name, const Ops &ops, const ArmDetection &detection,
           std::initializer_list<halide_target_feature_t> expected_features,
           bool expected_scalable_vector,
           bool expected_sme2 = false,
           int expected_sme_svl_bits = 0) {
    bool ok = true;
    const std::vector<int> got = sorted_features(ops.features);
    const std::vector<int> want = sorted_features(expected_features);
    if (ops.features.size() != got.size()) {
        printf("%s: reported duplicate features\n", name);
        ok = false;
    }
    if (got != want) {
        printf("%s: detected features\n  %s\nbut expected\n  %s\n",
               name, feature_names(got).c_str(), feature_names(want).c_str());
        ok = false;
    }
    if (detection.have_scalable_vector != expected_scalable_vector) {
        printf("%s: reported scalable vectors as %d but expected %d\n",
               name, (int)detection.have_scalable_vector, (int)expected_scalable_vector);
        ok = false;
    }
    if (detection.have_sme2 != expected_sme2) {
        printf("%s: reported SME2 as %d but expected %d\n",
               name, (int)detection.have_sme2, (int)expected_sme2);
        ok = false;
    }
    if (detection.sme_streaming_vector_bits != expected_sme_svl_bits) {
        printf("%s: reported SME streaming vector bits as %d but expected %d\n",
               name, detection.sme_streaming_vector_bits, expected_sme_svl_bits);
        ok = false;
    }
    return ok;
}

bool can_use_target_features_sim(const std::vector<int> &known,
                                 const std::vector<int> &available,
                                 std::initializer_list<halide_target_feature_t> requested) {
    for (halide_target_feature_t f : requested) {
        const int v = (int)f;
        if (std::binary_search(known.begin(), known.end(), v) &&
            !std::binary_search(available.begin(), available.end(), v)) {
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    bool ok = true;

    // Linux, AArch64: dot product and fp16 come from AT_HWCAP, SVE2 from
    // AT_HWCAP2, and SVE2 means we should go measure the vector width.
    {
        FakeAuxvOps ops;
        ops.hwcap = arm64_hwcap_asimddp | arm64_hwcap_asimdhp;
        ops.hwcap2 = arm64_hwcap2_sve2;
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Linux aarch64 with dotprod, fp16, sve2", ops, detection,
                    {halide_target_feature_arm_dot_prod,
                     halide_target_feature_arm_fp16,
                     halide_target_feature_sve2},
                    true);
    }

    // Plain SVE detection is deliberately disabled; its probe is short-circuited.
    // See sve_detection_enabled and https://github.com/halide/Halide/issues/8872.
    // A machine with SVE but not SVE2 should report no scalable vector at all.
    {
        FakeAuxvOps ops;
        ops.hwcap = arm64_hwcap_sve;
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Linux aarch64 with SVE but not SVE2", ops, detection, {}, false);
    }

    // ...and a machine with both reports only SVE2.
    {
        FakeAuxvOps ops;
        ops.hwcap = arm64_hwcap_sve;
        ops.hwcap2 = arm64_hwcap2_sve2;
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Linux aarch64 with SVE and SVE2", ops, detection,
                    {halide_target_feature_sve2}, true);
    }

    // This is the assertion that the two halves agree about SVE: if someone
    // flips sve_detection_enabled, they should expect to update the cases
    // above, and the compiler and runtime will change together.
    if (sve_detection_enabled) {
        printf("SVE detection has been enabled; update this test and check that "
               "Target.cpp and the runtime agree.\n");
        ok = false;
    }

    // Linux, 32-bit ARM: the same features live at different hwcap bits, and
    // there is no SVE of any kind.
    {
        FakeAuxvOps ops;
        ops.hwcap = arm32_hwcap_asimddp | arm32_hwcap_asimdhp;
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm32);
        ok &= check("Linux arm32 with dotprod and fp16", ops, detection,
                    {halide_target_feature_arm_dot_prod,
                     halide_target_feature_arm_fp16},
                    false);
    }

    // FEAT_I8MM is in AT_HWCAP2 on aarch64, but in AT_HWCAP on arm32.
    {
        FakeAuxvOps ops;
        ops.hwcap = arm64_hwcap_asimddp;
        ops.hwcap2 = arm64_hwcap2_i8mm;
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Linux aarch64 with dotprod and i8mm", ops, detection,
                    {halide_target_feature_arm_dot_prod,
                     halide_target_feature_arm_i8mm},
                    false);
    }

    {
        FakeAuxvOps ops;
        ops.hwcap = arm64_hwcap_asimddp | arm32_hwcap_i8mm;
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Linux aarch64 without i8mm", ops, detection,
                    {halide_target_feature_arm_dot_prod},
                    false);
    }

    {
        FakeAuxvOps ops;
        ops.hwcap = arm32_hwcap_asimddp | arm32_hwcap_i8mm;
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm32);
        ok &= check("Linux arm32 with dotprod and i8mm", ops, detection,
                    {halide_target_feature_arm_dot_prod,
                     halide_target_feature_arm_i8mm},
                    false);
    }

    // Linux, AArch64: SME2 from AT_HWCAP2. Linux auxv doesn't report SVL, so
    // sme_streaming_vector_bits stays 0 for libHalide to probe via rdsvl.
    {
        FakeAuxvOps ops;
        ops.hwcap2 = arm64_hwcap2_sme2;
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Linux aarch64 with SME2", ops, detection,
                    {halide_target_feature_sme2}, false, true, 0);
    }

    // The 64-bit bit positions must not be read on a 32-bit machine, or we'd
    // claim features the CPU doesn't have.
    {
        FakeAuxvOps ops;
        ops.hwcap = arm64_hwcap_asimddp | arm64_hwcap_asimdhp;
        ops.hwcap2 = arm64_hwcap2_sve2 | arm64_hwcap2_i8mm | arm64_hwcap2_sme2;
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm32);
        ok &= check("Linux arm32 doesn't read aarch64 hwcap bits", ops, detection, {}, false);
    }

    // macOS, Apple silicon.
    {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.optional.arm.FEAT_DotProd", 1},
                       {"hw.optional.arm.FEAT_FP16", 1}};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("macOS arm64", ops, detection,
                    {halide_target_feature_arm_dot_prod,
                     halide_target_feature_arm_fp16},
                    false);
        for (const std::string &name : ops.sysctls_queried) {
            if (name == "hw.cputype" || name == "hw.cpusubtype") {
                printf("macOS arm64: queried %s, but armv7s is 32-bit only\n", name.c_str());
                ok = false;
            }
        }
    }

    // A sysctl that exists but is zero means the feature is absent, and one
    // that doesn't exist at all must not be treated as present.
    {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.optional.arm.FEAT_DotProd", 0}};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("macOS arm64 without dotprod or fp16", ops, detection, {}, false);
    }

    // FEAT_I8MM is detected on its own, without needing to identify the
    // architecture version.
    {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.optional.arm.FEAT_I8MM", 1}};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("macOS arm64 with i8mm", ops, detection,
                    {halide_target_feature_arm_i8mm}, false);
    }

    {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.optional.arm.FEAT_I8MM", 0},
                       {"hw.optional.arm.FEAT_BF16", 1}};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("macOS arm64 without i8mm", ops, detection, {}, false);
    }

    // Apple arm64: SME2 with every supported sme_max_svl_b value. Both sme2 and
    // the exact sme_svl* feature must be marked available, and
    // sme_streaming_vector_bits must reflect sme_max_svl_b * 8.
    {
        struct SvlCase {
            int bytes;
            int bits;
            halide_target_feature_t feature;
        };
        const SvlCase svl_cases[] = {
            {16, 128, halide_target_feature_sme_svl128},
            {32, 256, halide_target_feature_sme_svl256},
            {64, 512, halide_target_feature_sme_svl512},
            {128, 1024, halide_target_feature_sme_svl1024},
            {256, 2048, halide_target_feature_sme_svl2048},
        };
        for (const SvlCase &tc : svl_cases) {
            FakeSysctlOps ops;
            ops.sysctls = {{"hw.optional.arm.FEAT_SME2", 1},
                           {"hw.optional.arm.sme_max_svl_b", tc.bytes}};
            const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
            const std::string label = "Apple arm64 SME2 with sme_max_svl_b=" + std::to_string(tc.bytes);
            ok &= check(label.c_str(), ops, detection,
                        {halide_target_feature_sme2, tc.feature},
                        false, true, tc.bits);
        }
    }

    // Apple arm64: FEAT_SME2=1 but sme_max_svl_b=0. Fail closed and report
    // neither SME2 nor any SVL feature.
    {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.optional.arm.FEAT_SME2", 1},
                       {"hw.optional.arm.sme_max_svl_b", 0}};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Apple arm64 FEAT_SME2=1 with sme_max_svl_b=0", ops, detection, {}, false, false, 0);
    }

    // Apple arm64: FEAT_SME2=1 but sme_max_svl_b sysctl is missing.
    {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.optional.arm.FEAT_SME2", 1}};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Apple arm64 FEAT_SME2=1 without sme_max_svl_b", ops, detection, {}, false, false, 0);
    }

    // Apple arm64: FEAT_SME2=1 with unsupported sme_max_svl_b values.
    for (int bad_svl_bytes : {-64, 48, 512}) {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.optional.arm.FEAT_SME2", 1},
                       {"hw.optional.arm.sme_max_svl_b", bad_svl_bytes}};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        const std::string label = "Apple arm64 FEAT_SME2=1 with unsupported sme_max_svl_b=" + std::to_string(bad_svl_bytes);
        ok &= check(label.c_str(), ops, detection, {}, false, false, 0);
    }

    // Apple arm64: FEAT_SME2=0 even when sme_max_svl_b is nonzero (e.g., SME1
    // only). Must not report SME2 or any SVL feature, and should not query
    // sme_max_svl_b.
    {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.optional.arm.FEAT_SME2", 0},
                       {"hw.optional.arm.sme_max_svl_b", 64}};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Apple arm64 FEAT_SME2=0 with sme_max_svl_b=64", ops, detection, {}, false, false, 0);
        for (const std::string &name : ops.sysctls_queried) {
            if (name == "hw.optional.arm.sme_max_svl_b") {
                printf("Apple arm64 FEAT_SME2=0: unexpectedly queried %s\n", name.c_str());
                ok = false;
            }
        }
    }

    // Apple AOT multitarget dispatch: verify known/available masks built from
    // for_each_detectable_arm_feature + detect_arm_features select only the
    // matching SVL slice on M4-class Apple silicon, and fall back to baseline
    // when sme_max_svl_b is 0.
    {
        std::vector<halide_target_feature_t> known_raw;
        for_each_detectable_arm_feature([&](halide_target_feature_t f) {
            known_raw.push_back(f);
        });
        const std::vector<int> known = sorted_features(known_raw);

        FakeSysctlOps m4_ops;
        m4_ops.sysctls = {{"hw.optional.arm.FEAT_DotProd", 1},
                          {"hw.optional.arm.FEAT_FP16", 1},
                          {"hw.optional.arm.FEAT_SME2", 1},
                          {"hw.optional.arm.sme_max_svl_b", 64}};
        (void)detect_arm_features(m4_ops, ArmArch::Arm64);
        const std::vector<int> m4_avail = sorted_features(m4_ops.features);
        if (!can_use_target_features_sim(known, m4_avail,
                                         {halide_target_feature_sme2, halide_target_feature_sme_svl512})) {
            printf("Apple AOT dispatch: M4 should accept sme2-sme_svl512\n");
            ok = false;
        }
        for (halide_target_feature_t wrong_svl : {halide_target_feature_sme_svl128,
                                                  halide_target_feature_sme_svl256,
                                                  halide_target_feature_sme_svl1024,
                                                  halide_target_feature_sme_svl2048}) {
            if (can_use_target_features_sim(known, m4_avail,
                                            {halide_target_feature_sme2, wrong_svl})) {
                printf("Apple AOT dispatch: M4 should reject mismatched SVL feature %s\n",
                       Halide::Target::feature_to_name((Halide::Target::Feature)wrong_svl).c_str());
                ok = false;
            }
        }

        FakeSysctlOps zero_svl_ops;
        zero_svl_ops.sysctls = {{"hw.optional.arm.FEAT_DotProd", 1},
                                {"hw.optional.arm.FEAT_FP16", 1},
                                {"hw.optional.arm.FEAT_SME2", 1},
                                {"hw.optional.arm.sme_max_svl_b", 0}};
        (void)detect_arm_features(zero_svl_ops, ArmArch::Arm64);
        const std::vector<int> zero_svl_avail = sorted_features(zero_svl_ops.features);
        if (can_use_target_features_sim(known, zero_svl_avail,
                                        {halide_target_feature_sme2, halide_target_feature_sme_svl512})) {
            printf("Apple AOT dispatch: sme_max_svl_b=0 must reject sme2-sme_svl512\n");
            ok = false;
        }
        if (!can_use_target_features_sim(known, zero_svl_avail, {})) {
            printf("Apple AOT dispatch: sme_max_svl_b=0 must accept baseline fallback\n");
            ok = false;
        }
    }

    // macOS, 32-bit: a Swift core is identified by cputype/cpusubtype, and
    // 32-bit ARM must never query or report SME2.
    {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.cputype", 12},
                       {"hw.cpusubtype", 11},
                       {"hw.optional.arm.FEAT_SME2", 1},
                       {"hw.optional.arm.sme_max_svl_b", 64}};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm32);
        ok &= check("macOS arm32 Swift", ops, detection,
                    {halide_target_feature_armv7s}, false, false, 0);
        for (const std::string &name : ops.sysctls_queried) {
            if (name == "hw.optional.arm.FEAT_SME2" || name == "hw.optional.arm.sme_max_svl_b") {
                printf("macOS arm32 Swift: unexpectedly queried %s\n", name.c_str());
                ok = false;
            }
        }
    }

    {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.cputype", 12}, {"hw.cpusubtype", 9}};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm32);
        ok &= check("macOS arm32 non-Swift", ops, detection, {}, false);
    }

    // macOS: the architecture version is detected separately from the
    // runtime-checked features. FEAT_I8MM and FEAT_BF16 together mean an
    // Armv8.6-A core; either alone, or a 32-bit process, isn't enough.
    {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.optional.arm.FEAT_DotProd", 1},
                       {"hw.optional.arm.FEAT_FP16", 1},
                       {"hw.optional.arm.FEAT_I8MM", 1},
                       {"hw.optional.arm.FEAT_BF16", 1}};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("macOS arm64 Armv8.6-A runtime features", ops, detection,
                    {halide_target_feature_arm_dot_prod,
                     halide_target_feature_arm_fp16,
                     halide_target_feature_arm_i8mm},
                    false);
        detect_arm_architecture_version(ops, ArmArch::Arm64);
        ok &= check("macOS arm64 Armv8.6-A", ops, detection,
                    {halide_target_feature_arm_dot_prod,
                     halide_target_feature_arm_fp16,
                     halide_target_feature_arm_i8mm,
                     halide_target_feature_armv86a},
                    false);
    }

    for (const auto &sysctls : std::vector<std::vector<std::pair<std::string, int>>>{
             {{"hw.optional.arm.FEAT_I8MM", 1}},
             {{"hw.optional.arm.FEAT_BF16", 1}},
             {{"hw.optional.arm.FEAT_I8MM", 1}, {"hw.optional.arm.FEAT_BF16", 0}},
         }) {
        FakeSysctlOps ops;
        ops.sysctls = sysctls;
        detect_arm_architecture_version(ops, ArmArch::Arm64);
        ok &= check("macOS arm64 without both FEAT_I8MM and FEAT_BF16", ops, ArmDetection{false, false, 0}, {}, false);
    }

    {
        FakeSysctlOps ops;
        ops.sysctls = {{"hw.optional.arm.FEAT_I8MM", 1},
                       {"hw.optional.arm.FEAT_BF16", 1}};
        detect_arm_architecture_version(ops, ArmArch::Arm32);
        ok &= check("macOS arm32 architecture version", ops, ArmDetection{false, false, 0}, {}, false);
    }

    // Other platforms don't report an architecture version.
    {
        FakeAuxvOps ops;
        ops.hwcap = ~0ull;
        ops.hwcap2 = ~0ull;
        detect_arm_architecture_version(ops, ArmArch::Arm64);
        ok &= check("Linux arm64 architecture version", ops, ArmDetection{false, false, 0}, {}, false);
    }

    {
        FakeWindowsOps ops;
        ops.windows_features = {pf_arm_fmac, pf_arm_v82_dp};
        detect_arm_architecture_version(ops, ArmArch::Arm64);
        ok &= check("Windows arm64 architecture version", ops, ArmDetection{false, false, 0}, {}, false);
    }

    // Windows on ARM.
    {
        FakeWindowsOps ops;
        ops.windows_features = {pf_arm_fmac, pf_arm_v82_dp, pf_arm_sve2};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Windows arm64", ops, detection,
                    {halide_target_feature_arm_fp16,
                     halide_target_feature_arm_dot_prod,
                     halide_target_feature_sve2},
                    true);
    }

    {
        FakeWindowsOps ops;
        ops.windows_features = {pf_arm_v82_dp, pf_arm_v82_i8mm};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Windows arm64 with i8mm", ops, detection,
                    {halide_target_feature_arm_dot_prod,
                     halide_target_feature_arm_i8mm},
                    false);
    }

    // Emulated floating point means the fp16 instructions aren't real, even
    // though the FMAC feature is reported.
    {
        FakeWindowsOps ops;
        ops.windows_features = {pf_floating_point_emulated, pf_arm_fmac};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Windows arm64 with emulated floating point", ops, detection, {}, false);
    }

    // SVE is masked off here too.
    {
        FakeWindowsOps ops;
        ops.windows_features = {pf_arm_sve};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Windows arm64 with SVE but not SVE2", ops, detection, {}, false);
    }

    // Windows on ARM64: SME2 via IsProcessorFeaturePresent. Windows doesn't
    // report SVL here, so sme_streaming_vector_bits remains 0.
    {
        FakeWindowsOps ops;
        ops.windows_features = {pf_arm_sme2};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm64);
        ok &= check("Windows arm64 with SME2", ops, detection,
                    {halide_target_feature_sme2}, false, true, 0);
    }

    // 32-bit Windows ARM must ignore AArch64 SME2.
    {
        FakeWindowsOps ops;
        ops.windows_features = {pf_arm_sme2};
        const ArmDetection detection = detect_arm_features(ops, ArmArch::Arm32);
        ok &= check("Windows arm32 ignores SME2", ops, detection, {}, false, false, 0);
    }

    if (!ok) {
        return 1;
    }

    printf("Success!\n");
    return 0;
}
