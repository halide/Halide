#include "Halide.h"
#include <stdio.h>

using namespace Halide;

int main(int argc, char **argv) {
    Target t1, t2;
    std::string ts;

    // Target("") should be exactly like get_host_target().
    t1 = get_host_target();
    t2 = Target("");
    if (t2 != t1) {
        printf("parse_from_string failure: %s\n", ts.c_str());
        return 1;
    }

    t1 = Target();
    ts = t1.to_string();
    if (ts != "arch_unknown-0-os_unknown") {
        printf("to_string failure: %s\n", ts.c_str());
        return 1;
    }
    // Note, this should *not* validate, since validate_target_string
    // now returns false if any of arch-bits-os are undefined
    if (Target::validate_target_string(ts)) {
        printf("validate_target_string failure: %s\n", ts.c_str());
        return 1;
    }

    // Don't attempt to roundtrip this: trying to create
    // a Target with unknown portions will now assert-fail.
    //
    // t2 = Target(ts);
    // if (t2 != t1) {
    //     printf("roundtrip failure: %s\n", ts.c_str());
    //     return 1;
    // }

    // Full specification round-trip:
    t1 = Target(Target::Linux, Target::X86, 32, {Target::SSE41});
    ts = t1.to_string();
    if (ts != "x86-32-linux-sse41") {
        printf("to_string failure: %s\n", ts.c_str());
        return 1;
    }
    if (!Target::validate_target_string(ts)) {
        printf("validate_target_string failure: %s\n", ts.c_str());
        return 1;
    }

    // "osx" is a deprecated alias for "macos": it should still parse, but
    // should print back out as "macos".
    t1 = Target("x86-64-osx");
    ts = t1.to_string();
    if (ts != "x86-64-macos") {
        printf("osx alias to_string failure: %s\n", ts.c_str());
        return 1;
    }
    if (t1.os != Target::MacOS || t1 != Target("x86-64-macos")) {
        printf("osx alias parse failure: %s\n", ts.c_str());
        return 1;
    }

    // Full specification round-trip, crazy features
    t1 = Target(Target::Android, Target::ARM, 32,
                {Target::JIT, Target::CUDA, Target::OpenCL,
                 Target::Debug});
    ts = t1.to_string();
    if (ts != "arm-32-android-cuda-debug-jit-opencl") {
        printf("to_string failure: %s\n", ts.c_str());
        return 1;
    }
    if (!Target::validate_target_string(ts)) {
        printf("validate_target_string failure: %s\n", ts.c_str());
        return 1;
    }

    // Expected failures:
    ts = "host-unknowntoken";
    if (Target::validate_target_string(ts)) {
        printf("validate_target_string failure: %s\n", ts.c_str());
        return 1;
    }

    ts = "x86-23";
    if (Target::validate_target_string(ts)) {
        printf("validate_target_string failure: %s\n", ts.c_str());
        return 1;
    }

    // bits == 0 is allowed only if arch_unknown and os_unknown are specified,
    // and no features are set
    ts = "x86-0";
    if (Target::validate_target_string(ts)) {
        printf("validate_target_string failure: %s\n", ts.c_str());
        return 1;
    }

    ts = "0-arch_unknown-os_unknown-sse41";
    if (Target::validate_target_string(ts)) {
        printf("validate_target_string failure: %s\n", ts.c_str());
        return 1;
    }

    // "host" is only supported as the first token
    ts = "opencl-host";
    if (Target::validate_target_string(ts)) {
        printf("validate_target_string failure: %s\n", ts.c_str());
        return 1;
    }

    // with_feature
    t1 = Target(Target::Linux, Target::X86, 32, {Target::SSE41});
    t2 = t1.with_feature(Target::NoAsserts).with_feature(Target::NoBoundsQuery);
    ts = t2.to_string();
    if (ts != "x86-32-linux-no_asserts-no_bounds_query-sse41") {
        printf("to_string failure: %s\n", ts.c_str());
        return 1;
    }

    // without_feature
    t1 = Target(Target::Linux, Target::X86, 32, {Target::SSE41, Target::NoAsserts});
    // Note that NoBoundsQuery wasn't set here, so 'without' is a no-op
    t2 = t1.without_feature(Target::NoAsserts).without_feature(Target::NoBoundsQuery);
    ts = t2.to_string();
    if (ts != "x86-32-linux-sse41") {
        printf("to_string failure: %s\n", ts.c_str());
        return 1;
    }

    // natural_vector_size
    // SSE4.1 is 16 bytes wide
    t1 = Target(Target::Linux, Target::X86, 32, {Target::SSE41});
    if (t1.natural_vector_size<uint8_t>() != 16) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<int16_t>() != 8) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<uint32_t>() != 4) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<float>() != 4) {
        printf("natural_vector_size failure\n");
        return 1;
    }

    // AVX is 32 bytes wide for float, but we treat as only 16 for integral types,
    // due to suboptimal integer instructions
    t1 = Target(Target::Linux, Target::X86, 32, {Target::SSE41, Target::AVX});
    if (t1.natural_vector_size<uint8_t>() != 16) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<int16_t>() != 8) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<uint32_t>() != 4) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<float>() != 8) {
        printf("natural_vector_size failure\n");
        return 1;
    }

    // AVX2 is 32 bytes wide
    t1 = Target(Target::Linux, Target::X86, 32, {Target::SSE41, Target::AVX, Target::AVX2});
    if (t1.natural_vector_size<uint8_t>() != 32) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<int16_t>() != 16) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<uint32_t>() != 8) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<float>() != 8) {
        printf("natural_vector_size failure\n");
        return 1;
    }

    // NEON is 16 bytes wide
    t1 = Target(Target::Linux, Target::ARM, 32);
    if (t1.natural_vector_size<uint8_t>() != 16) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<int16_t>() != 8) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<uint32_t>() != 4) {
        printf("natural_vector_size failure\n");
        return 1;
    }
    if (t1.natural_vector_size<float>() != 4) {
        printf("natural_vector_size failure\n");
        return 1;
    }

    t1 = Target("x86-64-linux-trace_all");
    ts = t1.to_string();
    if (!t1.features_all_of({Target::TraceLoads, Target::TraceStores, Target::TraceRealizations, Target::TraceBoundsRequired})) {
        printf("trace_all failure: %s\n", ts.c_str());
        return 1;
    }
    if (ts != "x86-64-linux-trace_all") {
        printf("trace_all to_string failure: %s\n", ts.c_str());
        return 1;
    }

    t1 = Target("arm-64-linux-armv87a-armv8a");
    t2 = Target("arm-64-linux-armv82a-armv83a");
    if (!t1.get_runtime_compatible_target(t2, t1)) {
        printf("get_runtime_compatible_target failure\n");
        return 1;
    }
    ts = t1.to_string();
    if (ts != "arm-64-linux-armv8a") {
        printf("get_runtime_compatible_target failure: %s\n", ts.c_str());
        return 1;
    }

    // Every Target::Feature must have a name, and that name must map back to
    // the same feature.
    for (int i = 0; i < (int)Target::FeatureEnd; i++) {
        Target::Feature f = (Target::Feature)i;
        std::string name = Target::feature_to_name(f);
        if (Target::feature_from_name(name) != f) {
            printf("Feature %d does not round-trip through its name (%s)\n", i, name.c_str());
            return 1;
        }
    }

    // gcd(a, b) == c, computed via get_runtime_compatible_target. An empty c
    // means the two targets have no compatible runtime.
    struct GcdTest {
        const char *a, *b, *c;
    };
    const GcdTest gcd_tests[] = {
        {"x86-64-linux-sse41-fma", "x86-64-linux-sse41-fma", "x86-64-linux-sse41-fma"},
        {"x86-64-linux-sse41-fma-no_asserts-no_runtime", "x86-64-linux-sse41-fma", "x86-64-linux-sse41-fma"},
        {"x86-64-linux-avx2-sse41", "x86-64-linux-sse41-fma", "x86-64-linux-sse41"},
        {"x86-64-linux-avx2-sse41", "x86-32-linux-sse41-fma", ""},
        {"x86-64-linux-cuda", "x86-64-linux", "x86-64-linux-cuda"},
        {"x86-64-linux-cuda-cuda_capability_50", "x86-64-linux-cuda", "x86-64-linux-cuda"},
        {"x86-64-linux-cuda-cuda_capability_50", "x86-64-linux-cuda-cuda_capability_30", "x86-64-linux-cuda-cuda_capability_30"},
        {"x86-64-linux-vulkan", "x86-64-linux", "x86-64-linux-vulkan"},
        {"x86-64-linux-vulkan-vk_v13", "x86-64-linux-vulkan", "x86-64-linux-vulkan"},
        {"x86-64-linux-vulkan-vk_v13", "x86-64-linux-vulkan-vk_v10", "x86-64-linux-vulkan-vk_v10"},
        {"hexagon-32-qurt-hvx_v65", "hexagon-32-qurt-hvx_v62", "hexagon-32-qurt-hvx_v62"},
        {"hexagon-32-qurt-hvx_v62", "hexagon-32-qurt", "hexagon-32-qurt"},
        {"hexagon-32-qurt-hvx_v62-hvx", "hexagon-32-qurt", ""},
        {"hexagon-32-qurt-hvx_v62-hvx", "hexagon-32-qurt-hvx", "hexagon-32-qurt-hvx"},
        {"x86-64-windows-d3d12compute-hlsl_sm66", "x86-64-windows-d3d12compute", "x86-64-windows-d3d12compute"},
        {"x86-64-windows-d3d12compute-hlsl_sm66", "x86-64-windows-d3d12compute-hlsl_sm60", "x86-64-windows-d3d12compute-hlsl_sm60"},
        {"x86-64-windows-d3d12compute-hlsl_sm62", "x86-64-windows-d3d12compute-hlsl_sm62", "x86-64-windows-d3d12compute-hlsl_sm62"},
        {"x86-64-windows-d3d12compute-hlsl_sm69", "x86-64-windows-d3d12compute", "x86-64-windows-d3d12compute"},
        {"x86-64-windows-d3d12compute-hlsl_sm69", "x86-64-windows-d3d12compute-hlsl_sm60", "x86-64-windows-d3d12compute-hlsl_sm60"},
        {"arm-64-ios-arm64e-arm_fp16", "arm-64-ios-arm64e", "arm-64-ios-arm64e"},
        {"arm-64-ios-arm64e-armv84a", "arm-64-ios-arm64e", "arm-64-ios-arm64e"},
        {"arm-64-ios-arm64e-armv85a", "arm-64-ios-arm64e-armv84a", "arm-64-ios-arm64e-armv84a"},
        {"arm-64-ios-arm64e", "arm-64-ios", ""},
        {"arm-64-ios-arm64e_x1-armv88a", "arm-64-ios-arm64e_x1", "arm-64-ios-arm64e_x1"},
        {"arm-64-ios-arm64e_x1-armv89a", "arm-64-ios-arm64e_x1-armv88a", "arm-64-ios-arm64e_x1-armv88a"},
        {"arm-64-ios-arm64e_x1", "arm-64-ios-arm64e", ""},
        {"arm-64-ios-arm64e_x1", "arm-64-ios-arm64e-armv87a", ""},
        {"arm-64-ios14.0", "arm-64-ios16.0", "arm-64-ios14.0"},
        {"arm-64-ios16.0", "arm-64-ios14.0", "arm-64-ios14.0"},
        {"arm-64-ios14.0", "arm-64-ios", "arm-64-ios14.0"},
        {"arm-64-ios", "arm-64-ios14.0", "arm-64-ios14.0"},
        {"arm-64-ios17.0", "arm-64-ios", "arm-64-ios"},
        {"arm-64-ios", "arm-64-ios17.0", "arm-64-ios"},
        {"arm-64-ios15.0", "arm-64-ios", "arm-64-ios"},
        {"arm-64-ios15.0", "arm-64-ios15.0", "arm-64-ios15.0"},
        {"x86-64-macos10.15", "x86-64-macos", "x86-64-macos10.15"},
        {"x86-64-macos", "x86-64-macos10.15", "x86-64-macos10.15"},
        {"arm-64-macos14.0", "arm-64-macos", "arm-64-macos"},
        {"arm-64-macos13.0", "arm-64-macos14.0", "arm-64-macos13.0"},
    };
    for (const auto &test : gcd_tests) {
        Target result{};
        Target a{test.a};
        Target b{test.b};
        if (a.get_runtime_compatible_target(b, result)) {
            if (std::string(test.c).empty() || result != Target{test.c}) {
                printf("Targets %s and %s were computed to have gcd %s but expected '%s'\n",
                       a.to_string().c_str(), b.to_string().c_str(), result.to_string().c_str(), test.c);
                return 1;
            }
        } else if (!std::string(test.c).empty()) {
            printf("Targets %s and %s were computed to have no gcd but %s was expected\n",
                   a.to_string().c_str(), b.to_string().c_str(), test.c);
            return 1;
        }
    }

    for (const char *s : {"arm-64-ios-arm64e", "arm-64-macos-arm64e",
                          "arm-64-ios-arm64e_x1", "arm-64-macos-arm64e_x1"}) {
        Target raw{s};
        Target implied = raw.with_implied_features();
        Target gcd{};
        if (!raw.get_runtime_compatible_target(implied, gcd) || gcd != raw) {
            printf("Expected gcd(%s, %s) == %s, got %s\n",
                   raw.to_string().c_str(), implied.to_string().c_str(),
                   raw.to_string().c_str(), gcd.to_string().c_str());
            return 1;
        }
    }

#ifdef HALIDE_WITH_EXCEPTIONS
    for (const char *bad_sim : {"arm-64-ios-arm64e-simulator",
                                "arm-64-ios-arm64e_x1-simulator"}) {
        bool threw = false;
        try {
            (void)Target(bad_sim);
        } catch (const Halide::Error &) {
            threw = true;
        }
        if (!threw) {
            printf("Expected Target(\"%s\") to fail validation.\n", bad_sim);
            return 1;
        }
    }
#endif

    if (Target().vector_bits != 0) {
        printf("Default Target vector_bits not 0.\n");
        return 1;
    }
    if (Target("arm-64-linux-sve2-vector_bits_512").vector_bits != 512) {
        printf("Vector bits not parsed correctly.\n");
        return 1;
    }
    Target with_vector_bits(Target::Linux, Target::ARM, 64, Target::ProcessorGeneric, {Target::SVE}, 512);
    if (with_vector_bits.vector_bits != 512) {
        printf("Vector bits not populated in constructor.\n");
        return 1;
    }
    if (Target(with_vector_bits.to_string()).vector_bits != 512) {
        printf("Vector bits not round tripped properly.\n");
        return 1;
    }
    Target with_vector_bits_sve2(Target::Linux, Target::ARM, 64, Target::ProcessorGeneric, {Target::SVE2}, 512);
    if (with_vector_bits_sve2.natural_vector_size(Int(32)) != 16) {
        printf("Wrong natural_vector_size.\n");
        return 1;
    }

    // SME streaming vector length
    if (Target().sme_streaming_vector_bits() != 0) {
        printf("Default Target SME SVL not 0.\n");
        return 1;
    }
    if (Target::sme_svl_feature_from_bits(1024) != Target::SME_SVL1024) {
        printf("SME SVL feature lookup failed.\n");
        return 1;
    }
    Target with_sme_svl(Target::Linux, Target::ARM, 64, Target::ProcessorGeneric, {Target::SVE2, Target::SME2, Target::SME_SVL1024}, 512);
    if (with_sme_svl.sme_streaming_vector_bits() != 1024) {
        printf("SME SVL not populated in constructor.\n");
        return 1;
    }

    // Minimum OS deployment target version (e.g. ios14.0, macos13.5)
    if (!Target().min_os_version.empty()) {
        printf("Default Target min_os_version not empty.\n");
        return 1;
    }
    if (Target::OSVersion().to_string() != "" ||
        Target::OSVersion(15).to_string() != "15.0" ||
        Target::OSVersion(15, 2).to_string() != "15.2" ||
        Target::OSVersion(15, 2, 1).to_string() != "15.2.1") {
        printf("OSVersion::to_string failure.\n");
        return 1;
    }
    if (!(Target::OSVersion(14, 0) < Target::OSVersion(14, 1)) ||
        !(Target::OSVersion(14, 1) < Target::OSVersion(14, 1, 1)) ||
        !(Target::OSVersion(14, 9, 9) < Target::OSVersion(15, 0, 0)) ||
        !(Target::OSVersion(15) == Target::OSVersion(15, 0, 0))) {
        printf("OSVersion comparison failure.\n");
        return 1;
    }
    {
        Target t_ios_14("arm-64-ios14");
        if (t_ios_14.min_os_version != Target::OSVersion(14, 0, 0) ||
            t_ios_14.to_string() != "arm-64-ios14.0" ||
            Target(t_ios_14.to_string()) != t_ios_14) {
            printf("ios14 parse/roundtrip failure: %s\n", t_ios_14.to_string().c_str());
            return 1;
        }
        Target t_ios_patch("arm-64-ios15.2.1-simulator");
        if (t_ios_patch.min_os_version != Target::OSVersion(15, 2, 1) ||
            !t_ios_patch.has_feature(Target::Simulator) ||
            t_ios_patch.to_string() != "arm-64-ios15.2.1-simulator" ||
            Target(t_ios_patch.to_string()) != t_ios_patch) {
            printf("ios15.2.1 parse/roundtrip failure: %s\n", t_ios_patch.to_string().c_str());
            return 1;
        }
        Target t_macos("x86-64-macos10.15");
        if (t_macos.min_os_version != Target::OSVersion(10, 15, 0) ||
            t_macos.to_string() != "x86-64-macos10.15") {
            printf("macos10.15 failure: %s\n", t_macos.to_string().c_str());
            return 1;
        }
        Target t_osx_alias("x86-64-osx10.15");
        if (t_osx_alias != t_macos || t_osx_alias.to_string() != "x86-64-macos10.15") {
            printf("osx10.15 alias failure: %s\n", t_osx_alias.to_string().c_str());
            return 1;
        }
        if (get_host_target().os == Target::MacOS) {
            Target t_host_ver("host-macos14.0");
            if (t_host_ver != get_host_target().with_min_os_version(Target::OSVersion(14, 0))) {
                printf("host-macos14.0 failure: %s\n", t_host_ver.to_string().c_str());
                return 1;
            }
        }
        Target t_ctor(Target::IOS, Target::ARM, 64, Target::ProcessorGeneric, {}, 0, Target::OSVersion(16, 4));
        if (t_ctor != Target("arm-64-ios16.4")) {
            printf("Target ctor min_os_version failure: %s\n", t_ctor.to_string().c_str());
            return 1;
        }
        Target t_with = Target("arm-64-macos").with_min_os_version(Target::OSVersion(13, 5));
        if (t_with != Target("arm-64-macos13.5")) {
            printf("Target::with_min_os_version failure: %s\n", t_with.to_string().c_str());
            return 1;
        }

        const char *bad_min_os_syntax[] = {
            "arm-64-ios0",
            "arm-64-ios0.0",
            "arm-64-ios0.1",
            "arm-64-ios15.",
            "arm-64-ios.15",
            "arm-64-ios15..0",
            "arm-64-ios15.0.0.1",
            "arm-64-ios+15",
            "arm-64-ios15.256",
            "arm-64-ios15.0.256",
            "arm-64-ios65536",
            "arm-64-ios15a",
            "arm-64-ios-14",
            "arm-64-ios-min_os_14.0",
            "arm-64-ios14.0-ios15.0",
            "0-arch_unknown-os_unknown15.0",
        };
        for (const char *bad : bad_min_os_syntax) {
            if (Target::validate_target_string(bad)) {
                printf("Expected validate_target_string(\"%s\") to return false.\n", bad);
                return 1;
            }
        }
#ifdef HALIDE_WITH_EXCEPTIONS
        for (const char *bad_os : {"arm-64-linux15.0", "x86-64-windows11.0"}) {
            bool threw = false;
            try {
                (void)Target(bad_os);
            } catch (const Halide::Error &) {
                threw = true;
            }
            if (!threw) {
                printf("Expected Target(\"%s\") to fail validation.\n", bad_os);
                return 1;
            }
        }
        {
            bool threw = false;
            try {
                (void)Target(Target::IOS, Target::ARM, 64, Target::ProcessorGeneric, {}, 0, Target::OSVersion(0, 1, 0));
            } catch (const Halide::Error &) {
                threw = true;
            }
            if (!threw) {
                printf("Expected out-of-range OSVersion(0, 1, 0) to fail validation.\n");
                return 1;
            }
        }
#endif
    }

    // Feature implications. Each entry is {input, set_implied_features result,
    // set-then-unset (minimal) result}.
    struct ImpliedTest {
        const char *input;
        const char *set_implied;
        const char *minimal;
    };
    const ImpliedTest implied_tests[] = {
        // x86 AVX family
        {"x86-64-linux-avx2",
         "x86-64-linux-sse41-avx-avx2-f16c-fma",
         "x86-64-linux-avx2"},
        {"x86-64-linux-avx512_skylake",
         "x86-64-linux-sse41-avx-avx2-f16c-fma-avx512-avx512_skylake",
         "x86-64-linux-avx512_skylake"},
        {"x86-64-linux-avx512_sapphirerapids",
         "x86-64-linux-sse41-avx-avx2-f16c-fma-avxvnni-avx512-avx512_skylake-avx512_cannonlake-avx512_zen4-avx512_sapphirerapids",
         "x86-64-linux-avx512_sapphirerapids"},
        // Redundantly-specified features collapse to the minimal form.
        {"x86-64-linux-sse41-avx-avx2-f16c-fma",
         "x86-64-linux-sse41-avx-avx2-f16c-fma",
         "x86-64-linux-avx2"},
        // AVX10.1 implications depend on vector_bits.
        {"x86-64-linux-avx10_1-vector_bits_512",
         "x86-64-linux-sse41-avx-avx2-f16c-fma-avxvnni-avx512-avx512_skylake-avx512_cannonlake-avx512_zen4-avx512_sapphirerapids-avx10_1-vector_bits_512",
         "x86-64-linux-avx10_1-vector_bits_512"},
        {"x86-64-linux-avx10_1",
         "x86-64-linux-avx10_1",
         "x86-64-linux-avx10_1"},
        // ARM v8.x cascade, and SVE/SVE2 cascading through arm_fp16.
        {"arm-64-linux-armv84a",
         "arm-64-linux-armv8a-armv81a-armv82a-armv83a-armv84a",
         "arm-64-linux-armv84a"},
        {"arm-64-linux-sve2",
         "arm-64-linux-armv8a-armv81a-armv82a-arm_fp16-arm_dot_prod-sve2",
         "arm-64-linux-sve2"},
        {"arm-64-linux-sme2-sme_svl512",
         "arm-64-linux-armv8a-armv81a-armv82a-arm_fp16-arm_dot_prod-sme2-sme_svl512",
         "arm-64-linux-sme2-sme_svl512"},
        // Apple silicon implies at least ARM v8.4a.
        {"arm-64-osx",
         "arm-64-osx-armv8a-armv81a-armv82a-armv83a-armv84a",
         "arm-64-osx"},
        // Apple arm64e implies ARM v8.3a and fp16 (plus v8.4a on macOS).
        {"arm-64-ios-arm64e",
         "arm-64-ios-armv8a-armv81a-armv82a-armv83a-arm_fp16-arm64e",
         "arm-64-ios-arm64e"},
        {"arm-64-macos-arm64e",
         "arm-64-macos-armv8a-armv81a-armv82a-armv83a-armv84a-arm_fp16-arm64e",
         "arm-64-macos-arm64e"},
        // Apple arm64e.x1 implies arm64e, ARM v8.7a, fp16, and dotprod.
        {"arm-64-ios-arm64e_x1",
         "arm-64-ios-armv8a-armv81a-armv82a-armv83a-armv84a-armv85a-armv86a-armv87a-arm_fp16-arm_dot_prod-arm64e-arm64e_x1",
         "arm-64-ios-arm64e_x1"},
        {"arm-64-macos-arm64e_x1",
         "arm-64-macos-armv8a-armv81a-armv82a-armv83a-armv84a-armv85a-armv86a-armv87a-arm_fp16-arm_dot_prod-arm64e-arm64e_x1",
         "arm-64-macos-arm64e_x1"},
        // Tracing loads/stores implies tracing realizations.
        {"x86-64-linux-trace_loads",
         "x86-64-linux-trace_loads-trace_realizations",
         "x86-64-linux-trace_loads"},
    };
    for (const auto &test : implied_tests) {
        Target set_result(test.input);
        set_result.set_implied_features();
        if (set_result.get_features_bitset() != Target(test.set_implied).get_features_bitset()) {
            printf("set_implied_features(%s) gave %s but expected %s\n",
                   test.input, set_result.to_string().c_str(), test.set_implied);
            return 1;
        }
        Target norm_result(test.input);
        norm_result.set_implied_features();
        norm_result.unset_implied_features();
        if (norm_result.get_features_bitset() != Target(test.minimal).get_features_bitset()) {
            printf("set then unset implied features on %s gave %s but expected %s\n",
                   test.input, norm_result.to_string().c_str(), test.minimal);
            return 1;
        }
    }

    printf("Success!\n");
    return 0;
}
