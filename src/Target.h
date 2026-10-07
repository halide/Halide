#ifndef HALIDE_TARGET_H
#define HALIDE_TARGET_H

/** \file
 * Defines the structure that describes a Halide target.
 */

#include <bitset>
#include <cstdint>
#include <string>

#include "DeviceAPI.h"
#include "Type.h"
#include "runtime/HalideRuntime.h"

namespace Halide {

/** A struct representing a target machine and os to generate code for. */
struct Target {
    /** The operating system used by the target. Determines which
     * system calls to generate.
     * Corresponds to os_name_map in Target.cpp. */
    enum OS {
        OSUnknown = 0,
        Linux,
        Windows,
        MacOS,
        OSX [[deprecated("Use Target::MacOS instead.")]] = MacOS,
        Android,
        IOS,
        QuRT,
        NoOS,
        Fuchsia,
        WebAssemblyRuntime,
        FreeBSD
    } os = OSUnknown;

    /** The architecture used by the target. Determines the
     * instruction set to use.
     * Corresponds to arch_name_map in Target.cpp. */
    enum Arch {
        ArchUnknown = 0,
        X86,
        ARM,
        Hexagon,
        POWERPC,
        WebAssembly,
        RISCV
    } arch = ArchUnknown;

    /** The bit-width of the target machine. Must be 0 for unknown, or 32 or 64. */
    int bits = 0;

    /** The bit-width of a vector register for targets where this is configurable and
     * targeting a fixed size is desired. The default of 0 indicates no assumption of
     * fixed size is allowed. */
    int vector_bits = 0;

    /** Represents a minimum OS deployment target version (major.minor.patch).
     * An empty version (0.0.0) indicates that no explicit minimum OS version
     * was specified on the Target. */
    struct OSVersion {
        int major_version = 0;
        int minor_version = 0;
        int patch_version = 0;

        constexpr OSVersion(int maj = 0, int min = 0, int pat = 0)
            : major_version(maj), minor_version(min), patch_version(pat) {
        }

        constexpr bool empty() const {
            return major_version == 0 && minor_version == 0 && patch_version == 0;
        }

        explicit constexpr operator bool() const {
            return !empty();
        }

        /** Format as "<major>.<minor>" (or "<major>.<minor>.<patch>" when
         * patch_version != 0), or "" if empty. */
        std::string to_string() const;

        /** Parse a version string of the form "<major>[.<minor>[.<patch>]]".
         * Returns true and populates result on success; leaves result unchanged
         * and returns false otherwise. */
        static bool parse(const std::string &s, OSVersion &result);

        constexpr bool operator==(const OSVersion &other) const {
            return major_version == other.major_version &&
                   minor_version == other.minor_version &&
                   patch_version == other.patch_version;
        }

        constexpr bool operator!=(const OSVersion &other) const {
            return !(*this == other);
        }

        constexpr bool operator<(const OSVersion &other) const {
            return major_version != other.major_version ? major_version < other.major_version :
                   minor_version != other.minor_version ? minor_version < other.minor_version :
                                                          patch_version < other.patch_version;
        }

        constexpr bool operator<=(const OSVersion &other) const {
            return !(other < *this);
        }

        constexpr bool operator>(const OSVersion &other) const {
            return other < *this;
        }

        constexpr bool operator>=(const OSVersion &other) const {
            return !(*this < other);
        }
    };

    /** Minimum OS deployment target version (currently supported on iOS and
     * macOS). When empty, falls back to IPHONEOS_DEPLOYMENT_TARGET /
     * MACOSX_DEPLOYMENT_TARGET if set, and otherwise to Halide's built-in
     * platform default. */
    OSVersion min_os_version;

    /** The specific processor to target or tune for. Mirrors
     * halide_target_processor_t in HalideRuntime.h and corresponds to
     * processor_name_map in Target.cpp.
     *
     * New entries should be added to the end. */
    enum Processor {
        /// Do not tune for any specific CPU. In practice, this means that halide will decide the tune CPU based on the enabled features.
        ProcessorGeneric = halide_target_processor_generic,
        K8 = halide_target_processor_k8,
        K8_SSE3 = halide_target_processor_k8_sse3,
        AMDFam10 = halide_target_processor_amdfam10,
        BtVer1 = halide_target_processor_btver1,
        BdVer1 = halide_target_processor_bdver1,
        BdVer2 = halide_target_processor_bdver2,
        BdVer3 = halide_target_processor_bdver3,
        BdVer4 = halide_target_processor_bdver4,
        BtVer2 = halide_target_processor_btver2,
        ZnVer1 = halide_target_processor_znver1,
        ZnVer2 = halide_target_processor_znver2,
        ZnVer3 = halide_target_processor_znver3,
        ZnVer4 = halide_target_processor_znver4,
        ZnVer5 = halide_target_processor_znver5,
    } processor_tune = ProcessorGeneric;

    /** Optional features a target can have.
     * Corresponds to feature_name_map in Target.cpp.
     * See definitions in HalideRuntime.h for full information.
     */
    enum Feature {
        JIT = halide_target_feature_jit,
        Debug = halide_target_feature_debug,
        EnableBacktraces = halide_target_feature_enable_backtraces,
        NoAsserts = halide_target_feature_no_asserts,
        NoBoundsQuery = halide_target_feature_no_bounds_query,
        SSE41 = halide_target_feature_sse41,
        AVX = halide_target_feature_avx,
        AVX2 = halide_target_feature_avx2,
        AVXVNNI = halide_target_feature_avxvnni,
        FMA = halide_target_feature_fma,
        FMA4 = halide_target_feature_fma4,
        F16C = halide_target_feature_f16c,
        ARMv7s = halide_target_feature_armv7s,
        NoNEON = halide_target_feature_no_neon,
        VSX = halide_target_feature_vsx,
        POWER_ARCH_2_07 = halide_target_feature_power_arch_2_07,
        CUDA = halide_target_feature_cuda,
        CUDACapability30 = halide_target_feature_cuda_capability30,
        CUDACapability32 = halide_target_feature_cuda_capability32,
        CUDACapability35 = halide_target_feature_cuda_capability35,
        CUDACapability50 = halide_target_feature_cuda_capability50,
        CUDACapability61 = halide_target_feature_cuda_capability61,
        CUDACapability70 = halide_target_feature_cuda_capability70,
        CUDACapability75 = halide_target_feature_cuda_capability75,
        CUDACapability80 = halide_target_feature_cuda_capability80,
        CUDACapability86 = halide_target_feature_cuda_capability86,
        CUDACapability89 = halide_target_feature_cuda_capability89,
        CUDACapability90 = halide_target_feature_cuda_capability90,
        CUDACapability100 = halide_target_feature_cuda_capability100,
        CUDACapability120 = halide_target_feature_cuda_capability120,
        OpenCL = halide_target_feature_opencl,
        CLDoubles = halide_target_feature_cl_doubles,
        CLHalf = halide_target_feature_cl_half,
        CLAtomics64 = halide_target_feature_cl_atomic64,
        EGL = halide_target_feature_egl,
        UserContext = halide_target_feature_user_context,
        Profile = halide_target_feature_profile,
        NoRuntime = halide_target_feature_no_runtime,
        Metal = halide_target_feature_metal,
        CPlusPlusMangling = halide_target_feature_c_plus_plus_mangling,
        LargeBuffers = halide_target_feature_large_buffers,
        HexagonDma = halide_target_feature_hexagon_dma,
        HVX_128 = halide_target_feature_hvx_128,
        HVX = HVX_128,
        HVX_v62 = halide_target_feature_hvx_v62,
        HVX_v65 = halide_target_feature_hvx_v65,
        HVX_v66 = halide_target_feature_hvx_v66,
        HVX_v68 = halide_target_feature_hvx_v68,
        FuzzFloatStores = halide_target_feature_fuzz_float_stores,
        SoftFloatABI = halide_target_feature_soft_float_abi,
        MSAN = halide_target_feature_msan,
        AVX512 = halide_target_feature_avx512,
        AVX512_KNL = halide_target_feature_avx512_knl,
        AVX512_Skylake = halide_target_feature_avx512_skylake,
        AVX512_Cannonlake = halide_target_feature_avx512_cannonlake,
        AVX512_SapphireRapids = halide_target_feature_avx512_sapphirerapids,
        AVX512_Zen4 = halide_target_feature_avx512_zen4,
        AVX512_Zen5 = halide_target_feature_avx512_zen5,
        TraceLoads = halide_target_feature_trace_loads,
        TraceStores = halide_target_feature_trace_stores,
        TraceRealizations = halide_target_feature_trace_realizations,
        TracePipeline = halide_target_feature_trace_pipeline,
        TraceBoundsRequired = halide_target_feature_trace_bounds_required,
        D3D12Compute = halide_target_feature_d3d12compute,
        StrictFloat = halide_target_feature_strict_float,
        TSAN = halide_target_feature_tsan,
        ASAN = halide_target_feature_asan,
        CheckUnsafePromises = halide_target_feature_check_unsafe_promises,
        EmbedBitcode = halide_target_feature_embed_bitcode,
        EnableLLVMLoopOpt = halide_target_feature_enable_llvm_loop_opt,
        WasmMvpOnly = halide_target_feature_wasm_mvponly,
        WasmSimd128 = halide_target_feature_wasm_simd128,
        WasmThreads = halide_target_feature_wasm_threads,
        WasmBulkMemory = halide_target_feature_wasm_bulk_memory,
        WebGPU = halide_target_feature_webgpu,
        SVE = halide_target_feature_sve,
        SVE2 = halide_target_feature_sve2,
        SME2 = halide_target_feature_sme2,
        SME_SVL128 = halide_target_feature_sme_svl128,
        SME_SVL256 = halide_target_feature_sme_svl256,
        SME_SVL512 = halide_target_feature_sme_svl512,
        SME_SVL1024 = halide_target_feature_sme_svl1024,
        SME_SVL2048 = halide_target_feature_sme_svl2048,
        ARMDotProd = halide_target_feature_arm_dot_prod,
        ARMFp16 = halide_target_feature_arm_fp16,
        LLVMLargeCodeModel = halide_llvm_large_code_model,
        RVV = halide_target_feature_rvv,
        ARMv8a = halide_target_feature_armv8a,
        ARMv81a = halide_target_feature_armv81a,
        ARMv82a = halide_target_feature_armv82a,
        ARMv83a = halide_target_feature_armv83a,
        ARMv84a = halide_target_feature_armv84a,
        ARMv85a = halide_target_feature_armv85a,
        ARMv86a = halide_target_feature_armv86a,
        ARMv87a = halide_target_feature_armv87a,
        ARMv88a = halide_target_feature_armv88a,
        ARMv89a = halide_target_feature_armv89a,
        SanitizerCoverage = halide_target_feature_sanitizer_coverage,
        ProfileByTimer = halide_target_feature_profile_by_timer,
        SPIRV = halide_target_feature_spirv,
        Vulkan = halide_target_feature_vulkan,
        VulkanInt8 = halide_target_feature_vulkan_int8,
        VulkanInt16 = halide_target_feature_vulkan_int16,
        VulkanInt64 = halide_target_feature_vulkan_int64,
        VulkanFloat16 = halide_target_feature_vulkan_float16,
        VulkanFloat64 = halide_target_feature_vulkan_float64,
        VulkanV10 = halide_target_feature_vulkan_version10,
        VulkanV12 = halide_target_feature_vulkan_version12,
        VulkanV13 = halide_target_feature_vulkan_version13,
        Semihosting = halide_target_feature_semihosting,
        AVX10_1 = halide_target_feature_avx10_1,
        X86APX = halide_target_feature_x86_apx,
        Simulator = halide_target_feature_simulator,
        HLSL_SM60 = halide_target_feature_hlsl_sm60,
        HLSL_SM61 = halide_target_feature_hlsl_sm61,
        HLSL_SM62 = halide_target_feature_hlsl_sm62,
        HLSL_SM63 = halide_target_feature_hlsl_sm63,
        HLSL_SM64 = halide_target_feature_hlsl_sm64,
        HLSL_SM65 = halide_target_feature_hlsl_sm65,
        HLSL_SM66 = halide_target_feature_hlsl_sm66,
        HLSL_SM67 = halide_target_feature_hlsl_sm67,
        HLSL_SM68 = halide_target_feature_hlsl_sm68,
        HLSL_SM69 = halide_target_feature_hlsl_sm69,
        NoMetadata = halide_target_feature_no_metadata,
        ARM64e = halide_target_feature_arm64e,
        ARM64eX1 = halide_target_feature_arm64e_x1,
        DebugSymbols = halide_target_feature_debug_symbols,
        DebugSymbolsConceptual = halide_target_feature_debug_symbols_conceptual,
        ARMI8MM = halide_target_feature_arm_i8mm,
        FeatureEnd = halide_target_feature_end
    };
    Target() = default;
    Target(OS o, Arch a, int b, Processor pt, const std::vector<Feature> &initial_features = std::vector<Feature>(),
           int vb = 0, OSVersion min_os = OSVersion())
        : os(o), arch(a), bits(b), vector_bits(vb), min_os_version(min_os), processor_tune(pt) {
        for (const auto &f : initial_features) {
            set_feature(f);
        }
        validate_features();
    }

    Target(OS o, Arch a, int b, const std::vector<Feature> &initial_features = std::vector<Feature>())
        : Target(o, a, b, ProcessorGeneric, initial_features) {
    }

    /** Given a string of the form used in HL_TARGET
     * (e.g. "x86-64-avx"), construct the Target it specifies. Note
     * that this always starts with the result of get_host_target(),
     * replacing only the parts found in the target string, so if you
     * omit (say) an OS specification, the host OS will be used
     * instead. An empty string is exactly equivalent to
     * get_host_target().
     *
     * Invalid target strings will fail with a user_error.
     */
    // @{
    explicit Target(const std::string &s);
    explicit Target(const char *s);
    // @}

    /** Check if a target string is valid. */
    static bool validate_target_string(const std::string &s);

    /** Return true if any of the arch/bits/os fields are "unknown"/0;
        return false otherwise. */
    bool has_unknowns() const;

    void set_feature(Feature f, bool value = true);

    void set_features(const std::vector<Feature> &features_to_set, bool value = true);

    /** Set any feature flags that are implied by the flags currently set. For
     * example, setting AVX2 implies AVX, so calling this on a target with the
     * AVX2 feature will also set the AVX feature. The set of implications is a
     * DAG, so this reaches a fixed point in a single pass. Call this before
     * inspecting a target's features, so that (e.g.) a check for SSE41
     * succeeds on an AVX2 target. */
    void set_implied_features();

    /** Unset any feature flags that are implied by other flags that remain
     * set, producing the minimal set of feature flags that
     * set_implied_features() would expand back to the same target. For
     * example, on a target with both AVX2 and AVX set, this unsets AVX (since
     * AVX2 implies it), but on a target with only AVX set it leaves AVX
     * alone. Call this before emitting a target as a string, to get a compact
     * canonical form. */
    void unset_implied_features();

    /** Return a copy of the target with set_implied_features() applied. */
    Target with_implied_features() const;

    /** Return a copy of the target with unset_implied_features() applied. */
    Target without_implied_features() const;

    bool has_feature(Feature f) const;

    bool has_feature(halide_target_feature_t f) const {
        return has_feature((Feature)f);
    }

    bool features_any_of(const std::vector<Feature> &test_features) const;

    bool features_all_of(const std::vector<Feature> &test_features) const;

    /** Return a copy of the target with the given feature set.
     * This is convenient when enabling certain features (e.g. NoBoundsQuery)
     * in an initialization list, where the target to be mutated may be
     * a const reference. */
    Target with_feature(Feature f) const;

    /** Return a copy of the target with the given feature cleared.
     * This is convenient when disabling certain features (e.g. NoBoundsQuery)
     * in an initialization list, where the target to be mutated may be
     * a const reference. */
    Target without_feature(Feature f) const;

    /** Return a copy of the target with the given minimum OS deployment target
     * version set. */
    Target with_min_os_version(OSVersion v) const;

    /** Is a fully feature GPU compute runtime enabled? I.e. is
     * Func::gpu_tile and similar going to work? Currently includes
     * CUDA, OpenCL, Metal and D3D12Compute. */
    bool has_gpu_feature() const;

    /** Does this target allow using a certain type. Generally all
     * types except 64-bit float and int/uint should be supported by
     * all backends.
     *
     * It is likely better to call the version below which takes a DeviceAPI.
     */
    bool supports_type(const Type &t) const;

    /** Does this target allow using a certain type on a certain device.
     * This is the preferred version of this routine.
     */
    bool supports_type(const Type &t, DeviceAPI device) const;

    /** Returns whether a particular device API can be used with this
     * Target. */
    bool supports_device_api(DeviceAPI api) const;

    /** If this Target (including all Features) requires a specific DeviceAPI,
     * return it. If it doesn't, return DeviceAPI::None.  If the Target has
     * features with multiple (different) DeviceAPI requirements, the result
     * will be an arbitrary DeviceAPI. */
    DeviceAPI get_required_device_api() const;

    bool operator==(const Target &other) const {
        return os == other.os &&
               arch == other.arch &&
               bits == other.bits &&
               processor_tune == other.processor_tune &&
               features == other.features &&
               vector_bits == other.vector_bits &&
               min_os_version == other.min_os_version;
    }

    bool operator!=(const Target &other) const {
        return !(*this == other);
    }

    /**
     * Create a "greatest common denominator" runtime target that is compatible with
     * both this target and \p other. Used by generators to conveniently select a suitable
     * runtime when linking together multiple functions.
     *
     * @param other The other target from which we compute the gcd target.
     * @param[out] result The gcd target if we return true, otherwise unmodified. Can be the same as *this.
     * @return Whether it was possible to find a compatible target (true) or not.
     */
    bool get_runtime_compatible_target(const Target &other, Target &result);

    /** Convert the Target into a string form that can be reconstituted
     * by merge_string(), which will always be of the form
     *
     *   arch-bits-os-processor-feature1-feature2...featureN.
     *
     * Note that is guaranteed that Target(t1.to_string()) == t1,
     * but not that Target(s).to_string() == s (since there can be
     * multiple strings that parse to the same Target)...
     * *unless* t1 contains 'unknown' fields (in which case you'll get a string
     * that can't be parsed, which is intentional).
     */
    std::string to_string() const;

    /** Given a data type, return an estimate of the "natural" vector size
     * for that data type when compiling for this Target. */
    int natural_vector_size(const Halide::Type &t) const;

    /** Return the fixed SME streaming vector length in bits selected by this target,
     * or 0 if no SME_SVL feature is set. */
    int sme_streaming_vector_bits() const;

    /** Given a data type, return an estimate of the "natural" vector size
     * for that data type when compiling for this Target. */
    template<typename data_t>
    int natural_vector_size() const {
        return natural_vector_size(type_of<data_t>());
    }

    /** Return true iff 64 bits and has_feature(LargeBuffers). */
    bool has_large_buffers() const {
        return bits == 64 && has_feature(LargeBuffers);
    }

    /** Return the maximum buffer size in bytes supported on this
     * Target. This is 2^31 - 1 except on 64-bit targets when the LargeBuffers
     * feature is enabled, which expands the maximum to 2^63 - 1. */
    int64_t maximum_buffer_size() const {
        if (has_large_buffers()) {
            return (((uint64_t)1) << 63) - 1;
        } else {
            return (((uint64_t)1) << 31) - 1;
        }
    }

    /** Get the minimum cuda capability found as an integer. Returns
     * 20 (our minimum supported cuda compute capability) if no cuda
     * features are set. */
    int get_cuda_capability_lower_bound() const;

    /** Get the minimum Vulkan capability found as an integer. Returns
     * 10 (our minimum supported Vulkan compute capability) if no Vulkan
     * features are set. */
    int get_vulkan_capability_lower_bound() const;

    /** Get the minimum D3D12Compute Shader Model version as an integer
     * (e.g. 60 for SM 6.0, 62 for SM 6.2). Returns 51 (SM 5.1, FXC path)
     * if no SM 6.x features are set, or -1 if D3D12Compute is not enabled. */
    int get_d3d12compute_capability_lower_bound() const;

    /** Get the minimum ARM v8.x capability found as an integer. Returns
     * -1 if no ARM v8.x features are set. */
    int get_arm_v8_lower_bound() const;

    /** Was libHalide compiled with support for this target? */
    bool supported() const;

    /** Return a bitset of the Featuress set in this Target (set = 1).
     * Note that while this happens to be the current internal representation,
     * that might not always be the case. */
    const std::bitset<FeatureEnd> &get_features_bitset() const {
        return features;
    }

    /** Return the name corresponding to a given Feature, in the form
     * used to construct Target strings (e.g., Feature::Debug is "debug" and not "Debug"). */
    static std::string feature_to_name(Target::Feature feature);

    /** Return the feature corresponding to a given name, in the form
     * used to construct Target strings (e.g., Feature::Debug is "debug" and not "Debug").
     * If the string is not a known feature name, return FeatureEnd. */
    static Target::Feature feature_from_name(const std::string &name);

    /** Return the SME_SVL feature corresponding to an SME streaming vector
     * length in bits, or FeatureEnd if no exact SME_SVL feature exists. */
    static Target::Feature sme_svl_feature_from_bits(int bits);

private:
    /** A bitmask that stores the active features. */
    std::bitset<FeatureEnd> features;

    /** Attempt to validate that all features set are sensible for the base Target.
     * This is *not* guaranteed to get all invalid combinations, but is intended
     * to catch at least the most common (e.g., setting arm-specific features on x86). */
    void validate_features() const;
};

/** Return the target corresponding to the host machine. */
Target get_host_target();

/** Return the target that Halide will use. If HL_TARGET is set it
 * uses that. Otherwise calls \ref get_host_target */
Target get_target_from_environment();

/** Return the target that Halide will use for jit-compilation. If
 * HL_JIT_TARGET is set it uses that. Otherwise calls \ref
 * get_host_target. Throws an error if the architecture, bit width,
 * and OS of the target do not match the host target, so this is only
 * useful for controlling the feature set. */
Target get_jit_target_from_environment();

/** Get the Target feature corresponding to a DeviceAPI. For device
 * apis that do not correspond to any single target feature, returns
 * Target::FeatureEnd */
Target::Feature target_feature_for_device_api(DeviceAPI api);

namespace Internal {

/** Return Halide's built-in default minimum OS deployment target version for
 * the given OS, or an empty OSVersion if none applies. */
Target::OSVersion default_min_os_version(Target::OS os);

/** Resolve the requested minimum OS deployment target version for a Target:
 * returns target.min_os_version if set, otherwise falls back to
 * IPHONEOS_DEPLOYMENT_TARGET (iOS) or MACOSX_DEPLOYMENT_TARGET (macOS), or an
 * empty OSVersion if neither is set. */
Target::OSVersion resolve_requested_min_os_version(const Target &target);

}  // namespace Internal

}  // namespace Halide

#endif
