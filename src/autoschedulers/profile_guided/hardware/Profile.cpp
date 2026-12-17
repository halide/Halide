#include "hardware/Profile.h"

#include "util/Json.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <dlfcn.h>
#include <pthread.h>
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#endif

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

constexpr const char *kLabel = "HardwareProfile JSON";

// Peak-rate model constants for the target presets and driver probes.
constexpr double kFlopsPerFma = 2.0;
constexpr double kEfficiencyCoreWeight = 0.5;  // E-core throughput relative to a P-core
constexpr double kCudaPresetBoostGhz = 1.7;
constexpr double kMetalPresetGhz = 1.3;
constexpr double kAppleGpuGhz = 1.35;
constexpr double kAppleFp32LanesPerGpuCore = 128.0;
constexpr double kOpenCLFp32LanesPerComputeUnit = 64.0;
constexpr double kSustainedOverPeakDramBw = 0.80;
constexpr double kAppleSustainedGbpsPerGpuCore = 11.0;
// Portable HLSL/SPIR-V shared-memory ceiling kept for Vulkan/D3D12 even when the driver reports more.
constexpr uint64_t kPortableShaderSharedBytes = 32768;

std::string arch_family_for_target(const Target &t) {
    switch (t.arch) {
    case Target::X86:
        return "x86_64";
    case Target::ARM:
        return "arm64";
    case Target::RISCV:
        return "riscv";
    case Target::WebAssembly:
        return "wasm";
    case Target::POWERPC:
        return "powerpc";
    case Target::Hexagon:
        return "hexagon";
    case Target::ArchUnknown:
        break;
    }
    return "unknown";
}

SimdInfo probe_simd_from_target(const Target &t) {
    SimdInfo simd;

    switch (t.arch) {
    case Target::X86: {
        const bool is_32bit = (t.bits == 32);
        const bool has_apx = t.has_feature(Target::X86APX);
        if (t.features_any_of({Target::AVX512,
                               Target::AVX512_KNL,
                               Target::AVX512_Skylake,
                               Target::AVX512_Cannonlake,
                               Target::AVX512_SapphireRapids,
                               Target::AVX512_Zen4,
                               Target::AVX512_Zen5})) {
            simd.vector_bits = 512;
            simd.num_vector_registers = is_32bit ? 8 : 32;
        } else if (t.features_any_of({Target::AVX2, Target::AVX})) {
            simd.vector_bits = 256;
            simd.num_vector_registers = is_32bit ? 8 : ((has_apx || t.has_feature(Target::AVX10_1)) ? 32 : 16);
        } else {
            simd.vector_bits = 128;
            simd.num_vector_registers = is_32bit ? 8 : (has_apx ? 32 : 16);
        }
        simd.fp16_native = t.features_any_of({Target::AVX512_SapphireRapids, Target::F16C});
        simd.dot_product_i8 = t.features_any_of({Target::AVX512_Cannonlake,
                                                 Target::AVX512_SapphireRapids,
                                                 Target::AVX512_Zen4,
                                                 Target::AVX512_Zen5,
                                                 Target::AVXVNNI});
        break;
    }
    case Target::ARM: {
        if (t.has_feature(Target::NoNEON)) {
            simd.vector_bits = 32;
            simd.num_vector_registers = 16;
        } else if (t.vector_bits > 0 && t.features_any_of({Target::SVE, Target::SVE2})) {
            // SME streaming vectors (`sme_svl*`) only apply to loops scheduled as streaming
            // tasks; ordinary codegen uses NEON or SVE, matching `Target::natural_vector_size`.
            simd.vector_bits = t.vector_bits;
            simd.num_vector_registers = 32;
        } else {
            simd.vector_bits = 128;
            simd.num_vector_registers = (t.bits == 32) ? 16 : 32;
        }
        simd.fp16_native = t.has_feature(Target::ARMFp16);
        simd.dot_product_i8 = t.has_feature(Target::ARMDotProd);
        break;
    }
    case Target::Hexagon: {
        if (t.has_feature(Target::HVX_128)) {
            simd.vector_bits = 1024;
            simd.num_vector_registers = 32;
        } else {
            simd.vector_bits = 64;
            simd.num_vector_registers = 16;
        }
        simd.fp16_native = t.features_any_of({Target::HVX_v65, Target::HVX_v66, Target::HVX_v68});
        simd.dot_product_i8 = t.has_feature(Target::HVX_128);
        break;
    }
    case Target::WebAssembly: {
        if (t.has_feature(Target::WasmSimd128)) {
            simd.vector_bits = 128;
            simd.num_vector_registers = 16;
        } else {
            simd.vector_bits = 32;
            simd.num_vector_registers = 16;
        }
        break;
    }
    case Target::RISCV: {
        if (t.has_feature(Target::RVV)) {
            simd.vector_bits = t.vector_bits > 0 ? t.vector_bits : 128;
            simd.num_vector_registers = 32;
        } else {
            simd.vector_bits = 32;
            simd.num_vector_registers = 16;
        }
        break;
    }
    case Target::POWERPC: {
        simd.vector_bits = 128;
        simd.num_vector_registers = t.has_feature(Target::VSX) ? 64 : 32;
        break;
    }
    case Target::ArchUnknown:
        break;
    }

    return simd;
}

uint64_t default_thread_stack_bytes_for_target(const Target &t) {
    if (t.arch == Target::WebAssembly || t.arch == Target::Hexagon || t.os == Target::NoOS) {
        return 262144ULL;  // 256 KiB embedded / Wasm default
    }
    if (t.os == Target::MacOS || t.os == Target::IOS) {
        return 524288ULL;  // 512 KiB Darwin worker pthread default
    }
    if (t.os == Target::Windows || t.os == Target::Android) {
        return 1048576ULL;  // 1 MiB PE / Bionic worker default
    }
    return 8388608ULL;  // 8 MiB Linux / BSD pthread default
}

// Typical core and cache figures for a target family, used when the host is not probed.
struct CpuPreset {
    int performance_cores;
    int efficiency_cores;
    int smt_threads_per_core;
    uint64_t l1d_bytes_per_core;
    uint64_t l1d_set_stride_bytes;
    uint64_t l2_bytes_per_core;
    bool l2_shared_across_cluster;
    int cores_per_l2_cluster;
    uint64_t slc_or_l3_bytes;
    int cache_line_bytes;
    int tlb_entries;
    int page_size_bytes;
};

constexpr uint64_t KiB = 1024;
constexpr uint64_t MiB = 1024 * KiB;

// clang-format off
//                                    P   E   SMT   L1D        stride    L2          shared   cl   SLC/L3     line   TLB    page
constexpr CpuPreset kX86Preset       {4,  0,  2,    32 * KiB,  4 * KiB,  1 * MiB,    false,   1,   8 * MiB,   64,    1024,  4096};
constexpr CpuPreset kX86Avx512Preset {8,  0,  2,    48 * KiB,  4 * KiB,  1 * MiB,    false,   1,   16 * MiB,  64,    1024,  4096};
constexpr CpuPreset kAppleMacPreset  {6,  4,  1,    64 * KiB,  8 * KiB,  4 * MiB,    true,    6,   16 * MiB,  128,   1024,  16384};
constexpr CpuPreset kAppleIOSPreset  {2,  4,  1,    64 * KiB,  8 * KiB,  4 * MiB,    true,    2,   16 * MiB,  128,   1024,  16384};
constexpr CpuPreset kArmPreset       {4,  0,  1,    64 * KiB,  4 * KiB,  512 * KiB,  false,   1,   4 * MiB,   64,    1024,  4096};
constexpr CpuPreset kWasmPreset      {1,  0,  1,    32 * KiB,  4 * KiB,  512 * KiB,  false,   1,   4 * MiB,   64,    1024,  4096};
constexpr CpuPreset kHexagonPreset   {4,  0,  1,    32 * KiB,  4 * KiB,  1 * MiB,    true,    4,   2 * MiB,   64,    512,   4096};
// clang-format on

void apply_cpu_preset(const CpuPreset &p, HardwareProfile &hw) {
    hw.core_topology.performance_cores = p.performance_cores;
    hw.core_topology.efficiency_cores = p.efficiency_cores;
    hw.core_topology.smt_threads_per_core = p.smt_threads_per_core;
    hw.cache_hierarchy.l1d_bytes_per_core = p.l1d_bytes_per_core;
    hw.cache_hierarchy.l1d_set_stride_bytes = p.l1d_set_stride_bytes;
    hw.cache_hierarchy.l2_bytes_per_core = p.l2_bytes_per_core;
    hw.cache_hierarchy.l2_shared_across_cluster = p.l2_shared_across_cluster;
    hw.cache_hierarchy.cores_per_l2_cluster = p.cores_per_l2_cluster;
    hw.cache_hierarchy.slc_or_l3_bytes = p.slc_or_l3_bytes;
    hw.cache_hierarchy.cache_line_bytes = p.cache_line_bytes;
    hw.cache_hierarchy.tlb_entries = p.tlb_entries;
    hw.cache_hierarchy.page_size_bytes = p.page_size_bytes;
}

// Applies the CPU preset for `t` (RISC-V, POWERPC and unknown targets keep the struct defaults).
void apply_target_cpu_defaults(const Target &t, HardwareProfile &hw) {
    hw.core_topology.thread_stack_bytes = default_thread_stack_bytes_for_target(t);
    switch (t.arch) {
    case Target::X86:
        apply_cpu_preset(hw.simd.vector_bits >= 512 ? kX86Avx512Preset : kX86Preset, hw);
        break;
    case Target::ARM:
        if (t.os == Target::MacOS || t.os == Target::IOS) {
            apply_cpu_preset(t.os == Target::MacOS ? kAppleMacPreset : kAppleIOSPreset, hw);
            hw.gpu.threadgroup_memory_bytes = 32 * KiB;
            hw.gpu.max_registers_per_thread = 128;
            hw.gpu.max_threads_per_sm = 1024;
            hw.gpu.max_blocks_per_sm = 32;
            hw.gpu.registers_per_sm = 65536;
        } else {
            apply_cpu_preset(kArmPreset, hw);
            if (t.os == Target::Android) {
                hw.core_topology.efficiency_cores = 4;
            }
        }
        break;
    case Target::WebAssembly:
        apply_cpu_preset(kWasmPreset, hw);
        if (t.has_feature(Target::WasmThreads)) {
            hw.core_topology.performance_cores = 4;
        }
        break;
    case Target::Hexagon:
        apply_cpu_preset(kHexagonPreset, hw);
        break;
    case Target::RISCV:
    case Target::POWERPC:
    case Target::ArchUnknown:
        break;
    }
}

#ifdef _WIN32

struct WinCoreEntry {
    WORD group = 0;
    uint64_t mask = 0;
    BYTE efficiency_class = 0;
    int logical_threads = 1;
};

struct HostCPUProbeData {
    bool valid = false;
    CoreTopology core_topology;
    CacheHierarchy cache_hierarchy;
};

// Queries Win32 `GetLogicalProcessorInformationEx` for `relationship`, returning an 8-byte aligned buffer and its byte length in `*bytes_out`.
std::vector<uint64_t> query_logical_processor_buffer(LOGICAL_PROCESSOR_RELATIONSHIP relationship,
                                                     DWORD *bytes_out) {
    *bytes_out = 0;
    GetLogicalProcessorInformationEx(relationship, nullptr, bytes_out);
    if (*bytes_out == 0) {
        return {};
    }

    std::vector<uint64_t> aligned_buf((*bytes_out + sizeof(uint64_t) - 1) / sizeof(uint64_t), 0);
    auto *raw_ptr = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(aligned_buf.data());
    if (!GetLogicalProcessorInformationEx(relationship, raw_ptr, bytes_out)) {
        *bytes_out = 0;
        return {};
    }
    return aligned_buf;
}

// Enumerates physical processor cores and their Win32 `EfficiencyClass` range into `*cores_out`, `*min_eff_out`, and `*max_eff_out`.
void enumerate_windows_physical_cores(std::vector<WinCoreEntry> *cores_out,
                                      BYTE *min_eff_out,
                                      BYTE *max_eff_out) {
    *min_eff_out = 255;
    *max_eff_out = 0;

    DWORD buf_bytes = 0;
    const std::vector<uint64_t> aligned_buf =
        query_logical_processor_buffer(RelationProcessorCore, &buf_bytes);
    if (aligned_buf.empty()) {
        return;
    }

    const auto *bytes = reinterpret_cast<const uint8_t *>(aligned_buf.data());
    constexpr DWORD kHeaderBytes = sizeof(LOGICAL_PROCESSOR_RELATIONSHIP) + sizeof(DWORD);
    for (DWORD offset = 0; offset + kHeaderBytes <= buf_bytes;) {
        const auto *info =
            reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(bytes + offset);
        if (info->Size == 0 || offset + info->Size > buf_bytes) {
            break;
        }
        offset += info->Size;
        if (info->Relationship != RelationProcessorCore) {
            continue;
        }

        const PROCESSOR_RELATIONSHIP &pr = info->Processor;
        int threads = 0;
        WORD primary_group = 0;
        uint64_t primary_mask = 0;
        for (WORD g = 0; g < pr.GroupCount; ++g) {
            const uint64_t m = static_cast<uint64_t>(pr.GroupMask[g].Mask);
            threads += popcount64(m);
            if (g == 0) {
                primary_group = pr.GroupMask[g].Group;
                primary_mask = m;
            }
        }
        *max_eff_out = (std::max)(*max_eff_out, pr.EfficiencyClass);
        *min_eff_out = (std::min)(*min_eff_out, pr.EfficiencyClass);
        cores_out->push_back({primary_group, primary_mask, pr.EfficiencyClass, (std::max)(1, threads)});
    }
}

// Summarizes P-core / E-core counts and SMT width into `*topo_out`; returns true if host core counts were resolved.
bool summarize_windows_core_topology(const std::vector<WinCoreEntry> &cores,
                                     BYTE min_eff_class,
                                     BYTE max_eff_class,
                                     const SYSTEM_INFO &sys_info,
                                     CoreTopology *topo_out) {
    if (!cores.empty()) {
        int p_cores = 0;
        int e_cores = 0;
        int max_p_smt = 1;
        for (const auto &c : cores) {
            if (max_eff_class == min_eff_class || c.efficiency_class == max_eff_class) {
                ++p_cores;
                max_p_smt = (std::max)(max_p_smt, c.logical_threads);
            } else {
                ++e_cores;
            }
        }
        topo_out->performance_cores = (std::max)(1, p_cores);
        topo_out->efficiency_cores = (std::max)(0, e_cores);
        topo_out->smt_threads_per_core = max_p_smt;
        return true;
    }

    if (sys_info.dwNumberOfProcessors > 0) {
        topo_out->performance_cores = static_cast<int>(sys_info.dwNumberOfProcessors);
        topo_out->efficiency_cores = 0;
        topo_out->smt_threads_per_core = 1;
        return true;
    }
    return false;
}

// Counts physical cores overlapping `cr.GroupMask` and sets `*overlaps_p_core_out` when any P-core shares the cache.
int count_sharing_cores_for_cache(const CACHE_RELATIONSHIP &cr,
                                  const std::vector<WinCoreEntry> &cores,
                                  BYTE min_eff_class,
                                  BYTE max_eff_class,
                                  int smt_threads_per_core,
                                  bool *overlaps_p_core_out) {
    const WORD cg = cr.GroupMask.Group;
    const uint64_t cm = static_cast<uint64_t>(cr.GroupMask.Mask);
    int sharing_cores = 0;
    bool overlaps_p_core = cores.empty();

    for (const auto &core : cores) {
        if (core.group == cg && (core.mask & cm) != 0) {
            ++sharing_cores;
            if (max_eff_class == min_eff_class || core.efficiency_class == max_eff_class) {
                overlaps_p_core = true;
            }
        }
    }
    if (sharing_cores <= 0) {
        const int logical_in_mask = popcount64(cm);
        const int smt = (std::max)(1, smt_threads_per_core);
        sharing_cores = (std::max)(1, logical_in_mask / smt);
    }

    *overlaps_p_core_out = overlaps_p_core;
    return sharing_cores;
}

// Probes Win32 L1d, L2 (including cluster sharing), L3, and cache-line sizes, preferring P-core descriptors on hybrid CPUs.
void probe_windows_cache_hierarchy(const std::vector<WinCoreEntry> &cores,
                                   BYTE min_eff_class,
                                   BYTE max_eff_class,
                                   int smt_threads_per_core,
                                   CacheHierarchy *cache_out) {
    DWORD buf_bytes = 0;
    const std::vector<uint64_t> aligned_buf =
        query_logical_processor_buffer(RelationCache, &buf_bytes);
    if (aligned_buf.empty()) {
        return;
    }

    const auto *bytes = reinterpret_cast<const uint8_t *>(aligned_buf.data());
    constexpr DWORD kHeaderBytes = sizeof(LOGICAL_PROCESSOR_RELATIONSHIP) + sizeof(DWORD);
    uint64_t best_l1d = 0;
    bool best_l1d_is_p = false;
    uint64_t best_l2 = 0;
    int best_l2_cluster_cores = 1;
    bool best_l2_is_p = false;
    uint64_t total_l3 = 0;

    for (DWORD offset = 0; offset + kHeaderBytes <= buf_bytes;) {
        const auto *info =
            reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(bytes + offset);
        if (info->Size == 0 || offset + info->Size > buf_bytes) {
            break;
        }
        offset += info->Size;
        if (info->Relationship != RelationCache) {
            continue;
        }

        const CACHE_RELATIONSHIP &cr = info->Cache;
        if (cr.Type != CacheData && cr.Type != CacheUnified) {
            continue;
        }

        bool overlaps_p_core = false;
        const int sharing_cores = count_sharing_cores_for_cache(
            cr, cores, min_eff_class, max_eff_class, smt_threads_per_core, &overlaps_p_core);

        if (cr.LineSize > 0 && (cr.Level == 1 || cr.Level == 2) &&
            (overlaps_p_core || cache_out->cache_line_bytes <= 0)) {
            cache_out->cache_line_bytes = static_cast<int>(cr.LineSize);
        }

        const uint64_t sz = static_cast<uint64_t>(cr.CacheSize);
        if (sz == 0) {
            continue;
        }
        if (cr.Level == 1) {
            if ((overlaps_p_core && !best_l1d_is_p) ||
                (overlaps_p_core == best_l1d_is_p && sz > best_l1d)) {
                best_l1d = sz;
                best_l1d_is_p = overlaps_p_core;
            }
        } else if (cr.Level == 2) {
            if ((overlaps_p_core && !best_l2_is_p) ||
                (overlaps_p_core == best_l2_is_p && sz > best_l2)) {
                best_l2 = sz;
                best_l2_cluster_cores = sharing_cores;
                best_l2_is_p = overlaps_p_core;
            }
        } else if (cr.Level == 3) {
            total_l3 += sz;
        }
    }

    if (best_l1d > 0) {
        cache_out->l1d_bytes_per_core = best_l1d;
    }
    if (best_l2 > 0) {
        cache_out->l2_bytes_per_core = best_l2;
        cache_out->l2_shared_across_cluster = (best_l2_cluster_cores > 1);
        cache_out->cores_per_l2_cluster = (std::max)(1, best_l2_cluster_cores);
    }
    if (total_l3 > 0) {
        cache_out->slc_or_l3_bytes = total_l3;
    }
}

// Queries Windows host CPU core topology, page size, and cache hierarchy starting from `seed` defaults.
HostCPUProbeData query_windows_host_cpu(const HardwareProfile &seed) {
    HostCPUProbeData out;
    out.core_topology = seed.core_topology;
    out.cache_hierarchy = seed.cache_hierarchy;

    SYSTEM_INFO sys_info{};
    GetSystemInfo(&sys_info);
    if (sys_info.dwPageSize > 0) {
        out.cache_hierarchy.page_size_bytes = static_cast<int>(sys_info.dwPageSize);
    }

    std::vector<WinCoreEntry> cores;
    BYTE min_eff_class = 255;
    BYTE max_eff_class = 0;
    enumerate_windows_physical_cores(&cores, &min_eff_class, &max_eff_class);
    out.valid = summarize_windows_core_topology(
        cores, min_eff_class, max_eff_class, sys_info, &out.core_topology);
    ULONG_PTR stack_low = 0;
    ULONG_PTR stack_high = 0;
    GetCurrentThreadStackLimits(&stack_low, &stack_high);
    if (stack_high > stack_low && (stack_high - stack_low) >= 65536ULL) {
        out.core_topology.thread_stack_bytes = static_cast<uint64_t>(stack_high - stack_low);
    } else {
        out.core_topology.thread_stack_bytes = 1048576ULL;
    }
    probe_windows_cache_hierarchy(
        cores, min_eff_class, max_eff_class, out.core_topology.smt_threads_per_core, &out.cache_hierarchy);
    return out;
}

void probe_host_cpu_into(HardwareProfile &hw) {
    static const HostCPUProbeData cached = query_windows_host_cpu(hw);
    if (cached.valid) {
        hw.core_topology = cached.core_topology;
        hw.cache_hierarchy = cached.cache_hierarchy;
    }
}

#elif defined(__APPLE__)

// Forward declaration for Apple Silicon System Level Cache (SLC) sizing.
int query_apple_gpu_core_count();

bool sysctl_read_i64(const char *name, int64_t *out) {
    int64_t buf = 0;
    size_t sz = sizeof(buf);
    if (sysctlbyname(name, &buf, &sz, nullptr, 0) != 0) {
        return false;
    }
    if (sz == sizeof(int32_t)) {
        int32_t v32 = 0;
        sz = sizeof(v32);
        if (sysctlbyname(name, &v32, &sz, nullptr, 0) != 0) {
            return false;
        }
        *out = static_cast<int64_t>(v32);
        return true;
    }
    if (sz == sizeof(int64_t)) {
        *out = buf;
        return true;
    }
    return false;
}

bool sysctl_read_string(const char *name, std::string *out) {
    char buf[64] = {};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname(name, buf, &sz, nullptr, 0) != 0) {
        return false;
    }
    *out = std::string(buf, strnlen(buf, sz));
    return true;
}

// One `hw.perflevel<N>` core class (Apple Silicon); level 0 is the fastest.
struct ApplePerfLevel {
    int cores = 0;
    int64_t l1d_bytes = 0;
    int64_t l2_bytes = 0;
    int cpus_per_l2 = 0;
    bool efficiency = false;
};

std::vector<ApplePerfLevel> query_apple_perf_levels() {
    std::vector<ApplePerfLevel> levels;
    int64_t n = 0;
    if (!sysctl_read_i64("hw.nperflevels", &n) || n <= 0) {
        return levels;
    }
    for (int64_t i = 0; i < n; ++i) {
        const std::string prefix = "hw.perflevel" + std::to_string(i) + ".";
        auto read = [&](const char *key, int64_t *v) {
            return sysctl_read_i64((prefix + key).c_str(), v) && *v > 0;
        };
        ApplePerfLevel level;
        int64_t v = 0;
        if (!read("physicalcpu", &v)) {
            continue;
        }
        level.cores = static_cast<int>(v);
        level.l1d_bytes = read("l1dcachesize", &v) ? v : 0;
        level.l2_bytes = read("l2cachesize", &v) ? v : 0;
        level.cpus_per_l2 = read("cpusperl2", &v) ? static_cast<int>(v) : 0;
        // Only the "Efficiency" class is slower; e.g. M5 Max pairs "Super" with "Performance"
        // cores, both of which Halide's thread pool uses at full speed.
        std::string name;
        level.efficiency = sysctl_read_string((prefix + "name").c_str(), &name) ? (name == "Efficiency") : (i > 0);
        levels.push_back(level);
    }
    return levels;
}

void probe_host_cpu_into(HardwareProfile &hw) {
    int64_t phys_cpu = 0;
    int64_t logical_cpu = 0;
    const bool has_phys = sysctl_read_i64("hw.physicalcpu", &phys_cpu) && phys_cpu > 0;
    const bool has_logical = sysctl_read_i64("hw.logicalcpu", &logical_cpu) && logical_cpu > 0;

    int p_cores = 0;
    int e_cores = 0;
    int p_perf_levels = 0;
    uint64_t total_p_l2_bytes = 0;
    // Caches of the performance-class level with the least of each per core: parallel loops
    // spread over every performance-class core, so tiles must fit the smallest of them.
    const ApplePerfLevel *l1_level = nullptr;
    const ApplePerfLevel *l2_level = nullptr;
    const std::vector<ApplePerfLevel> levels = query_apple_perf_levels();
    for (const ApplePerfLevel &level : levels) {
        if (level.efficiency) {
            e_cores += level.cores;
            continue;
        }
        p_cores += level.cores;
        ++p_perf_levels;
        if (level.l2_bytes > 0) {
            const int clusters = (level.cpus_per_l2 > 0) ?
                                     ((level.cores + level.cpus_per_l2 - 1) / level.cpus_per_l2) :
                                     level.cores;
            total_p_l2_bytes += static_cast<uint64_t>((std::max)(1, clusters)) *
                                static_cast<uint64_t>(level.l2_bytes);
        }
        if (level.l1d_bytes > 0 && (!l1_level || level.l1d_bytes < l1_level->l1d_bytes)) {
            l1_level = &level;
        }
        auto l2_per_core = [](const ApplePerfLevel &l) {
            return l.l2_bytes / (std::max)(1, l.cpus_per_l2);
        };
        if (level.l2_bytes > 0 && (!l2_level || l2_per_core(level) < l2_per_core(*l2_level))) {
            l2_level = &level;
        }
    }

    if (p_cores > 0) {
        hw.core_topology.performance_cores = p_cores;
        hw.core_topology.efficiency_cores = e_cores;
        hw.core_topology.heterogeneous_perf_cores = (p_perf_levels >= 2);
    } else if (has_phys) {
        hw.core_topology.performance_cores = static_cast<int>(phys_cpu);
        hw.core_topology.efficiency_cores = 0;
    }

    if (has_phys && has_logical && logical_cpu >= phys_cpu) {
        hw.core_topology.smt_threads_per_core =
            (std::max)(1, static_cast<int>(logical_cpu / phys_cpu));
    }

    int64_t val = 0;
    if (l1_level) {
        hw.cache_hierarchy.l1d_bytes_per_core = static_cast<uint64_t>(l1_level->l1d_bytes);
    } else if (sysctl_read_i64("hw.l1dcachesize", &val) && val > 0) {
        hw.cache_hierarchy.l1d_bytes_per_core = static_cast<uint64_t>(val);
    }

    if (l2_level) {
        hw.cache_hierarchy.l2_bytes_per_core = static_cast<uint64_t>(l2_level->l2_bytes);
    } else if (sysctl_read_i64("hw.l2cachesize", &val) && val > 0) {
        hw.cache_hierarchy.l2_bytes_per_core = static_cast<uint64_t>(val);
    }

    if (l2_level && l2_level->cpus_per_l2 > 0) {
        hw.cache_hierarchy.l2_shared_across_cluster = (l2_level->cpus_per_l2 > 1);
        hw.cache_hierarchy.cores_per_l2_cluster = l2_level->cpus_per_l2;
    } else if (p_cores > 0 && hw.arch_family == "arm64") {
        hw.cache_hierarchy.l2_shared_across_cluster = (hw.core_topology.performance_cores > 1);
        hw.cache_hierarchy.cores_per_l2_cluster = (std::max)(1, hw.core_topology.performance_cores);
    }

    if (sysctl_read_i64("hw.l3cachesize", &val) && val > 0) {
        hw.cache_hierarchy.slc_or_l3_bytes = static_cast<uint64_t>(val);
    } else if (hw.arch_family == "arm64") {
        // Darwin does not expose Apple Silicon's System Level Cache (SLC) via sysctl; across
        // Base / Pro / Max / Ultra dies SLC scales at ~1.2 MiB per GPU core and is at least the
        // aggregate performance-cluster L2 capacity.
        const int gpu_cores = query_apple_gpu_core_count();
        constexpr uint64_t kStepBytes = 8ULL << 20;
        const uint64_t from_gpu =
            gpu_cores > 0 ?
                (((static_cast<uint64_t>(gpu_cores) * 1258291ULL) + kStepBytes / 2) / kStepBytes) * kStepBytes :
                0ULL;
        const uint64_t floor_bytes =
            (std::max)(uint64_t{16} << 20,
                       (std::max)(total_p_l2_bytes, hw.cache_hierarchy.l2_bytes_per_core * 2ULL));
        hw.cache_hierarchy.slc_or_l3_bytes = std::clamp(
            (std::max)(from_gpu, floor_bytes), uint64_t{16} << 20, uint64_t{128} << 20);
    }

    if (sysctl_read_i64("hw.cachelinesize", &val) && val > 0) {
        hw.cache_hierarchy.cache_line_bytes = static_cast<int>(val);
    }
    if (sysctl_read_i64("hw.pagesize", &val) && val > 0) {
        hw.cache_hierarchy.page_size_bytes = static_cast<int>(val);
    }
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0) {
        size_t stack_sz = 0;
        if (pthread_attr_getstacksize(&attr, &stack_sz) == 0 && stack_sz >= 65536U) {
            hw.core_topology.thread_stack_bytes = static_cast<uint64_t>(stack_sz);
        }
        pthread_attr_destroy(&attr);
    }
}

#elif defined(__linux__)

bool read_trimmed_sysfs_line(const std::string &path, std::string *out) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        return false;
    }
    std::string line;
    if (!std::getline(ifs, line)) {
        return false;
    }
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) {
        line.pop_back();
    }
    size_t start = 0;
    while (start < line.size() && std::isspace(static_cast<unsigned char>(line[start]))) {
        ++start;
    }
    *out = line.substr(start);
    return !out->empty();
}

int count_cpus_in_list(const std::string &list_str) {
    int total = 0;
    size_t pos = 0;
    while (pos < list_str.size()) {
        size_t comma = list_str.find(',', pos);
        std::string part = (comma == std::string::npos) ?
                               list_str.substr(pos) :
                               list_str.substr(pos, comma - pos);
        pos = (comma == std::string::npos) ? list_str.size() : (comma + 1);

        size_t dash = part.find('-');
        if (dash == std::string::npos) {
            if (!part.empty() && std::isdigit(static_cast<unsigned char>(part[0]))) {
                ++total;
            }
        } else {
            int lo = std::atoi(part.substr(0, dash).c_str());
            int hi = std::atoi(part.substr(dash + 1).c_str());
            if (hi >= lo && lo >= 0) {
                total += (hi - lo + 1);
            }
        }
    }
    return total;
}

uint64_t parse_sysfs_size_bytes(const std::string &s) {
    if (s.empty()) {
        return 0;
    }
    size_t idx = 0;
    uint64_t val = 0;
    while (idx < s.size() && std::isdigit(static_cast<unsigned char>(s[idx]))) {
        val = val * 10ULL + static_cast<uint64_t>(s[idx] - '0');
        ++idx;
    }
    if (idx < s.size()) {
        switch (s[idx]) {
        case 'K':
        case 'k':
            val *= 1024ULL;
            break;
        case 'M':
        case 'm':
            val *= 1024ULL * 1024ULL;
            break;
        case 'G':
        case 'g':
            val *= 1024ULL * 1024ULL * 1024ULL;
            break;
        default:
            break;
        }
    }
    return val;
}

void probe_host_cpu_into(HardwareProfile &hw) {
    long online_cpus = sysconf(_SC_NPROCESSORS_ONLN);
    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz > 0) {
        hw.cache_hierarchy.page_size_bytes = static_cast<int>(page_sz);
    }

    int smt = 1;
    std::string siblings;
    if (read_trimmed_sysfs_line("/sys/devices/system/cpu/cpu0/topology/thread_siblings_list", &siblings)) {
        int count = count_cpus_in_list(siblings);
        if (count >= 1) {
            smt = count;
        }
    }
    hw.core_topology.smt_threads_per_core = smt;

    std::string p_cpus_str;
    std::string e_cpus_str;
    if (read_trimmed_sysfs_line("/sys/devices/system/cpu/cpu_core/cpus", &p_cpus_str) &&
        read_trimmed_sysfs_line("/sys/devices/system/cpu/cpu_atom/cpus", &e_cpus_str)) {
        int p_logical = count_cpus_in_list(p_cpus_str);
        int e_logical = count_cpus_in_list(e_cpus_str);
        if (p_logical > 0) {
            hw.core_topology.performance_cores = (std::max)(1, p_logical / smt);
            hw.core_topology.efficiency_cores = (std::max)(0, e_logical);
        }
    } else if (online_cpus > 0) {
        hw.core_topology.performance_cores = (std::max)(1, static_cast<int>(online_cpus) / smt);
        hw.core_topology.efficiency_cores = 0;
    }

    for (int idx = 0; idx < 16; ++idx) {
        std::string base = "/sys/devices/system/cpu/cpu0/cache/index" + std::to_string(idx);
        std::string level_str;
        if (!read_trimmed_sysfs_line(base + "/level", &level_str)) {
            break;
        }
        int level = std::atoi(level_str.c_str());

        std::string type_str;
        if (read_trimmed_sysfs_line(base + "/type", &type_str) && type_str == "Instruction") {
            continue;
        }

        std::string line_sz_str;
        if (read_trimmed_sysfs_line(base + "/coherency_line_size", &line_sz_str)) {
            int line_sz = std::atoi(line_sz_str.c_str());
            if (line_sz > 0) {
                hw.cache_hierarchy.cache_line_bytes = line_sz;
            }
        }

        std::string size_str;
        uint64_t bytes = 0;
        if (read_trimmed_sysfs_line(base + "/size", &size_str)) {
            bytes = parse_sysfs_size_bytes(size_str);
        }
        if (bytes == 0) {
            continue;
        }

        int shared_cores = 1;
        std::string shared_str;
        if (read_trimmed_sysfs_line(base + "/shared_cpu_list", &shared_str)) {
            int shared_logical = count_cpus_in_list(shared_str);
            if (shared_logical > 0) {
                shared_cores = (std::max)(1, shared_logical / smt);
            }
        }

        if (level == 1) {
            hw.cache_hierarchy.l1d_bytes_per_core = bytes;
        } else if (level == 2) {
            hw.cache_hierarchy.l2_bytes_per_core = bytes;
            hw.cache_hierarchy.l2_shared_across_cluster = (shared_cores > 1);
            hw.cache_hierarchy.cores_per_l2_cluster = shared_cores;
        } else if (level == 3) {
            hw.cache_hierarchy.slc_or_l3_bytes = bytes;
        }
    }
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0) {
        size_t stack_sz = 0;
        if (pthread_attr_getstacksize(&attr, &stack_sz) == 0 && stack_sz >= 65536U) {
            hw.core_topology.thread_stack_bytes = static_cast<uint64_t>(stack_sz);
        }
        pthread_attr_destroy(&attr);
    }
}

#else

void probe_host_cpu_into(HardwareProfile &) {
}

#endif

// Estimates sustained DRAM bandwidth, peak FP32 GFLOPS, and roofline ridge point for CPU targets.
void compute_cpu_memory_system_defaults(const Target &t, HardwareProfile &hw) {
    const int p_cores = (std::max)(1, hw.core_topology.performance_cores);
    const int e_cores = (std::max)(0, hw.core_topology.efficiency_cores);
    const double active_core_equiv =
        (hw.core_topology.scheduler_policy == "all_cores") ?
            (static_cast<double>(p_cores) + kEfficiencyCoreWeight * static_cast<double>(e_cores)) :
            static_cast<double>(p_cores);
    const int total_physical_cores = p_cores + e_cores;
    const double fp32_lanes = (std::max)(1.0, static_cast<double>(hw.simd.vector_bits) / 32.0);

    double ghz = 3.0;
    double flops_per_lane_per_cycle = 4.0;  // 2 FMA pipes * 2 FLOPs/FMA
    double dram_bw_gbps = std::clamp(34.0 + 4.0 * static_cast<double>(total_physical_cores), 50.0, 200.0);

    if (t.arch == Target::WebAssembly) {
        ghz = 2.0;
        flops_per_lane_per_cycle = 2.0;
        dram_bw_gbps = 32.0;
    } else if (t.arch == Target::Hexagon) {
        ghz = 1.5;
        flops_per_lane_per_cycle = 2.0;
        dram_bw_gbps = 40.0;
    } else if (t.arch == Target::RISCV) {
        ghz = 2.0;
        flops_per_lane_per_cycle = 2.0;
        dram_bw_gbps = 50.0;
    } else if (t.arch == Target::ARM && (t.os == Target::MacOS || t.os == Target::IOS)) {
        ghz = 3.2;
        flops_per_lane_per_cycle = 4.0;
        dram_bw_gbps = std::clamp(44.0 + 6.0 * static_cast<double>(total_physical_cores), 68.0, 400.0);
    }

    hw.memory_system.sustained_dram_bw_gbps = dram_bw_gbps;
    hw.memory_system.peak_fp32_gflops = active_core_equiv * ghz * flops_per_lane_per_cycle * fp32_lanes;
    hw.memory_system.ridge_point_flops_per_byte =
        hw.memory_system.peak_fp32_gflops / hw.memory_system.sustained_dram_bw_gbps;
}

int cuda_fp32_cores_per_sm(int major, int minor) {
    switch (major) {
    case 3:
        return 192;
    case 5:
        return 128;
    case 6:
        return (minor == 0) ? 64 : 128;
    case 7:
        return 64;
    case 8:
        return (minor == 0) ? 64 : 128;
    default:
        return (major >= 9) ? 128 : 64;
    }
}

// Static GPU limits and roofline figures for one GPU API, used before (or instead of) a
// live driver probe. Every preset uses 32-wide SIMD groups, 16-byte vector loads, and
// 4-byte shared-memory banks.
struct GpuPreset {
    int compute_units;
    int max_threads_per_group;
    uint64_t shared_mem_bytes;
    int max_registers_per_thread;
    double dram_bw_gbps;
    double peak_fp32_gflops;
    int shared_memory_banks = 32;
    int max_vector_lanes = 16;
};

GpuPreset cuda_gpu_preset(const Target &t) {
    const int cc = t.get_cuda_capability_lower_bound();
    const int major = (cc >= 30) ? (cc / 10) : 7;
    const int minor = (cc >= 30) ? (cc % 10) : 5;
    const int cus = (cc >= 80) ? 68 : 40;
    const int max_regs = (major == 3 && minor == 0) ? 63 : 255;
    const double bw_gbps = (cc >= 80) ? 600.0 : 360.0;
    const double gflops =
        static_cast<double>(cus) * static_cast<double>(cuda_fp32_cores_per_sm(major, minor)) * kFlopsPerFma *
        kCudaPresetBoostGhz;
    return {cus, 1024, 49152, max_regs, bw_gbps, gflops, /*shared_memory_banks=*/32, /*max_vector_lanes=*/16};
}

GpuPreset metal_gpu_preset(const Target &t) {
    const int cus = (t.os == Target::IOS) ? 6 : 16;
    const double bw_gbps = (t.os == Target::IOS) ? 68.0 : 150.0;
    const double gflops = static_cast<double>(cus) * kAppleFp32LanesPerGpuCore * kFlopsPerFma * kMetalPresetGhz;
    return {cus, 1024, 32768, 128, bw_gbps, gflops, /*shared_memory_banks=*/32, /*max_vector_lanes=*/4};
}

struct PortableGpuPreset {
    Target::Feature api;
    GpuPreset preset;
};

// Checked in order after CUDA and Metal; the first API the target enables wins.
const PortableGpuPreset kPortableGpuPresets[] = {
    {Target::Vulkan, {32, 1024, 32768, 128, 320.0, 8192.0, /*shared_memory_banks=*/32, /*max_vector_lanes=*/4}},
    {Target::D3D12Compute, {36, 1024, 32768, 128, 360.0, 9216.0, /*shared_memory_banks=*/32, /*max_vector_lanes=*/4}},
    {Target::OpenCL, {24, 512, 32768, 128, 240.0, 4096.0, /*shared_memory_banks=*/32, /*max_vector_lanes=*/16}},
    {Target::WebGPU, {16, 256, 16384, 128, 160.0, 2048.0, /*shared_memory_banks=*/16, /*max_vector_lanes=*/4}},
};

void apply_gpu_preset(const GpuPreset &p, HardwareProfile &hw) {
    hw.gpu.compute_units = p.compute_units;
    hw.gpu.warp_or_simdgroup_width = 32;
    hw.gpu.max_threads_per_threadgroup = p.max_threads_per_group;
    hw.gpu.threadgroup_memory_bytes = p.shared_mem_bytes;
    hw.gpu.max_registers_per_thread = p.max_registers_per_thread;
    hw.gpu.max_vector_load_bytes = 16;
    hw.gpu.max_vector_lanes = p.max_vector_lanes;
    hw.gpu.shared_memory_banks = p.shared_memory_banks;
    hw.gpu.shared_bank_width_bytes = 4;
    hw.memory_system.sustained_dram_bw_gbps = p.dram_bw_gbps;
    hw.memory_system.peak_fp32_gflops = p.peak_fp32_gflops;
}

// Populates deterministic GPU and memory roofline defaults from `Target` GPU API features before optional live driver probing.
void apply_gpu_api_defaults(const Target &t, HardwareProfile &hw) {
    hw.gpu.present = true;

    if (t.has_feature(Target::CUDA)) {
        apply_gpu_preset(cuda_gpu_preset(t), hw);
        hw.gpu.supports_fp64 = true;
        hw.gpu.supports_int64 = true;
    } else if (t.has_feature(Target::Metal)) {
        apply_gpu_preset(metal_gpu_preset(t), hw);
        hw.gpu.unified_memory = (t.arch == Target::ARM);
        hw.gpu.supports_fp64 = false;
        hw.gpu.supports_int64 = true;
    } else {
        for (const PortableGpuPreset &p : kPortableGpuPresets) {
            if (t.has_feature(p.api)) {
                apply_gpu_preset(p.preset, hw);
                break;
            }
        }
        if (t.has_feature(Target::OpenCL)) {
            hw.gpu.supports_fp64 = t.has_feature(Target::CLDoubles);
            hw.gpu.supports_int64 = true;
        } else if (t.has_feature(Target::Vulkan)) {
            hw.gpu.supports_fp64 = t.has_feature(Target::VulkanFloat64);
            hw.gpu.supports_int64 = t.has_feature(Target::VulkanInt64);
        } else {
            hw.gpu.supports_fp64 = false;
            hw.gpu.supports_int64 = false;
        }
    }

    hw.memory_system.ridge_point_flops_per_byte =
        hw.memory_system.peak_fp32_gflops / hw.memory_system.sustained_dram_bw_gbps;
}

// Calling convention of the CUDA driver and OpenCL entry points (`__stdcall` on 32-bit Windows).
#if defined(_WIN32) && !defined(_WIN64)
#define PGAS_DRIVER_API __stdcall
#else
#define PGAS_DRIVER_API
#endif

// Candidate GPU driver library names per host OS, most specific first.
#ifdef _WIN32
constexpr const char *kCudaLibraries[] = {"nvcuda.dll"};
constexpr const char *kOpenCLLibraries[] = {"OpenCL.dll"};
#elif defined(__APPLE__)
constexpr const char *kCudaLibraries[] = {"libcuda.dylib", "/Library/Frameworks/CUDA.framework/CUDA"};
constexpr const char *kOpenCLLibraries[] = {"/System/Library/Frameworks/OpenCL.framework/OpenCL"};
#else
constexpr const char *kCudaLibraries[] = {"libcuda.so.1", "libcuda.so"};
constexpr const char *kOpenCLLibraries[] = {"libOpenCL.so.1", "libOpenCL.so"};
#endif

// Loads the first library in `names` that opens; nullptr when none do (or the host has no
// dynamic loader). Driver libraries stay loaded for the life of the process.
template<size_t N>
void *open_first_library(const char *const (&names)[N]) {
    for (const char *name : names) {
#ifdef _WIN32
        if (HMODULE mod = LoadLibraryA(name)) {
            return reinterpret_cast<void *>(mod);
        }
#elif defined(__linux__) || defined(__APPLE__)
        if (void *mod = dlopen(name, RTLD_LAZY | RTLD_LOCAL)) {
            return mod;
        }
#else
        (void)name;
#endif
    }
    return nullptr;
}

// Looks up `name` in a library returned by `open_first_library`, cast to function pointer type `Fn`.
template<typename Fn>
Fn lookup_symbol(void *lib, const char *name) {
    if (lib == nullptr) {
        return nullptr;
    }
#ifdef _WIN32
    return reinterpret_cast<Fn>(GetProcAddress(reinterpret_cast<HMODULE>(lib), name));
#elif defined(__linux__) || defined(__APPLE__)
    return reinterpret_cast<Fn>(dlsym(lib, name));
#else
    (void)name;
    return nullptr;
#endif
}

struct CudaDriverApi {
    using CuResult = int;
    using CuDevice = int;
    using CuInitFn = CuResult(PGAS_DRIVER_API *)(unsigned int);
    using CuDeviceGetCountFn = CuResult(PGAS_DRIVER_API *)(int *);
    using CuDeviceGetFn = CuResult(PGAS_DRIVER_API *)(CuDevice *, int);
    using CuDeviceGetAttributeFn = CuResult(PGAS_DRIVER_API *)(int *, int, CuDevice);

    bool available = false;
    CuInitFn cu_init = nullptr;
    CuDeviceGetCountFn cu_device_get_count = nullptr;
    CuDeviceGetFn cu_device_get = nullptr;
    CuDeviceGetAttributeFn cu_device_get_attribute = nullptr;

    static const CudaDriverApi &instance() {
        static const CudaDriverApi api = load();
        return api;
    }

private:
    static CudaDriverApi load() {
        CudaDriverApi api;
        void *lib = open_first_library(kCudaLibraries);
        api.cu_init = lookup_symbol<CuInitFn>(lib, "cuInit");
        api.cu_device_get_count = lookup_symbol<CuDeviceGetCountFn>(lib, "cuDeviceGetCount");
        api.cu_device_get = lookup_symbol<CuDeviceGetFn>(lib, "cuDeviceGet");
        api.cu_device_get_attribute = lookup_symbol<CuDeviceGetAttributeFn>(lib, "cuDeviceGetAttribute");
        api.available = api.cu_init && api.cu_device_get && api.cu_device_get_attribute && api.cu_init(0) == 0;
        return api;
    }
};

constexpr int kCuAttrMaxThreadsPerBlock = 1;
constexpr int kCuAttrMaxSharedMemPerBlock = 8;
constexpr int kCuAttrWarpSize = 10;
constexpr int kCuAttrMaxRegistersPerBlock = 12;
constexpr int kCuAttrClockRateKHz = 13;
constexpr int kCuAttrMultiprocessorCount = 16;
constexpr int kCuAttrMemoryClockRateKHz = 36;
constexpr int kCuAttrGlobalMemoryBusWidthBits = 37;
constexpr int kCuAttrComputeCapabilityMajor = 75;
constexpr int kCuAttrComputeCapabilityMinor = 76;
constexpr int kCuAttrMaxSharedMemPerBlockOptin = 97;

// Selects the CUDA device ordinal from `HL_GPU_DEVICE` when set, otherwise choosing the highest-SM-count device.
int select_cuda_device_ordinal(const CudaDriverApi &cuda) {
    const std::string gpu_env = get_env_variable("HL_GPU_DEVICE");
    if (!gpu_env.empty()) {
        return (std::max)(0, std::atoi(gpu_env.c_str()));
    }
    if (!cuda.cu_device_get_count) {
        return 0;
    }

    int count = 0;
    if (cuda.cu_device_get_count(&count) != 0 || count <= 1) {
        return 0;
    }

    int best_ordinal = 0;
    int best_sms = -1;
    for (int i = 0; i < count; ++i) {
        CudaDriverApi::CuDevice candidate_dev = 0;
        int sms = 0;
        if (cuda.cu_device_get(&candidate_dev, i) == 0 &&
            cuda.cu_device_get_attribute(&sms, kCuAttrMultiprocessorCount, candidate_dev) == 0 &&
            sms >= best_sms) {
            best_sms = sms;
            best_ordinal = i;
        }
    }
    return best_ordinal;
}

// Queries SM count, warp size, block threads, shared memory, compute capability, and register cap into `*gpu_out`.
void probe_cuda_compute_limits(const CudaDriverApi &cuda,
                               CudaDriverApi::CuDevice dev,
                               GPUInfo *gpu_out,
                               int *cc_major_out,
                               int *cc_minor_out) {
    auto query_attr = [&](int attr, int *val) -> bool {
        return cuda.cu_device_get_attribute(val, attr, dev) == 0;
    };

    int sm_count = 0;
    if (query_attr(kCuAttrMultiprocessorCount, &sm_count) && sm_count > 0) {
        gpu_out->compute_units = sm_count;
    }

    int warp_size = 0;
    if (query_attr(kCuAttrWarpSize, &warp_size) && warp_size > 0) {
        gpu_out->warp_or_simdgroup_width = warp_size;
    }

    int max_threads = 0;
    if (query_attr(kCuAttrMaxThreadsPerBlock, &max_threads) && max_threads > 0) {
        gpu_out->max_threads_per_threadgroup = max_threads;
    }

    // Halide's CUDA runtime launches kernels without `cuFuncSetAttribute(MAX_DYNAMIC_SHARED_SIZE_BYTES)`,
    // so prefer the default per-block shared memory limit and fall back to opt-in only if unavailable.
    int shared_mem_default = 0;
    int shared_mem_optin = 0;
    if (query_attr(kCuAttrMaxSharedMemPerBlock, &shared_mem_default) && shared_mem_default > 0) {
        gpu_out->threadgroup_memory_bytes = static_cast<uint64_t>(shared_mem_default);
    } else if (query_attr(kCuAttrMaxSharedMemPerBlockOptin, &shared_mem_optin) && shared_mem_optin > 0) {
        gpu_out->threadgroup_memory_bytes = static_cast<uint64_t>(shared_mem_optin);
    }

    int cc_major = 7;
    int cc_minor = 5;
    query_attr(kCuAttrComputeCapabilityMajor, &cc_major);
    query_attr(kCuAttrComputeCapabilityMinor, &cc_minor);
    *cc_major_out = cc_major;
    *cc_minor_out = cc_minor;

    const int arch_reg_cap = (cc_major == 3 && cc_minor == 0) ? 63 : 255;
    int regs_per_block = 0;
    if (query_attr(kCuAttrMaxRegistersPerBlock, &regs_per_block) && regs_per_block > 0) {
        const int warp = (std::max)(1, gpu_out->warp_or_simdgroup_width);
        gpu_out->max_registers_per_thread =
            (std::min)(arch_reg_cap, (std::max)(32, regs_per_block / warp));
    } else {
        gpu_out->max_registers_per_thread = arch_reg_cap;
    }
}

// Queries CUDA memory bus/clock attributes to refine sustained DRAM bandwidth, FP32 GFLOPS, and ridge point in `*mem_out`.
void probe_cuda_memory_and_throughput(const CudaDriverApi &cuda,
                                      CudaDriverApi::CuDevice dev,
                                      const GPUInfo &gpu,
                                      int cc_major,
                                      int cc_minor,
                                      MemorySystem *mem_out) {
    auto query_attr = [&](int attr, int *val) -> bool {
        return cuda.cu_device_get_attribute(val, attr, dev) == 0;
    };

    int mem_clock_khz = 0;
    int mem_bus_bits = 0;
    if (query_attr(kCuAttrMemoryClockRateKHz, &mem_clock_khz) && mem_clock_khz > 0 &&
        query_attr(kCuAttrGlobalMemoryBusWidthBits, &mem_bus_bits) && mem_bus_bits > 0) {
        // DDR effective rate = 2 transfers per clock; sustain ~80% of theoretical peak.
        const double peak_bw_gbps = 2.0 * static_cast<double>(mem_clock_khz) *
                                    (static_cast<double>(mem_bus_bits) / 8.0) * 1.0e-6;
        if (peak_bw_gbps > 20.0) {
            mem_out->sustained_dram_bw_gbps = kSustainedOverPeakDramBw * peak_bw_gbps;
        }
    }

    int sm_clock_khz = 0;
    if (query_attr(kCuAttrClockRateKHz, &sm_clock_khz) && sm_clock_khz > 0 && gpu.compute_units > 0) {
        const double cores_per_sm = static_cast<double>(cuda_fp32_cores_per_sm(cc_major, cc_minor));
        const double gflops = static_cast<double>(gpu.compute_units) * cores_per_sm * kFlopsPerFma *
                              (static_cast<double>(sm_clock_khz) * 1.0e-6);
        if (gflops > 10.0) {
            mem_out->peak_fp32_gflops = gflops;
        }
    }

    if (mem_out->sustained_dram_bw_gbps > 0.0) {
        mem_out->ridge_point_flops_per_byte =
            mem_out->peak_fp32_gflops / mem_out->sustained_dram_bw_gbps;
    }
}

// Refines `hw.gpu` and `hw.memory_system` via dynamic CUDA Driver API queries when `nvcuda`/`libcuda` is present.
void try_probe_cuda_device(HardwareProfile &hw) {
    const CudaDriverApi &cuda = CudaDriverApi::instance();
    if (!cuda.available) {
        return;
    }

    const int ordinal = select_cuda_device_ordinal(cuda);
    CudaDriverApi::CuDevice dev = 0;
    if (cuda.cu_device_get(&dev, ordinal) != 0) {
        return;
    }

    int cc_major = 7;
    int cc_minor = 5;
    probe_cuda_compute_limits(cuda, dev, &hw.gpu, &cc_major, &cc_minor);
    probe_cuda_memory_and_throughput(cuda, dev, hw.gpu, cc_major, cc_minor, &hw.memory_system);
}

struct OpenCLApi {
    using ClInt = int32_t;
    using ClUint = uint32_t;
    using ClUlong = uint64_t;
    using ClPlatformId = void *;
    using ClDeviceId = void *;
    using ClGetPlatformIDsFn = ClInt(PGAS_DRIVER_API *)(ClUint, ClPlatformId *, ClUint *);
    using ClGetDeviceIDsFn = ClInt(PGAS_DRIVER_API *)(ClPlatformId, ClUlong, ClUint, ClDeviceId *, ClUint *);
    using ClGetDeviceInfoFn = ClInt(PGAS_DRIVER_API *)(ClDeviceId, ClUint, size_t, void *, size_t *);

    ClGetPlatformIDsFn get_platforms = nullptr;
    ClGetDeviceIDsFn get_devices = nullptr;
    ClGetDeviceInfoFn get_info = nullptr;

    bool available() const {
        return get_platforms && get_devices && get_info;
    }

    static const OpenCLApi &instance() {
        static const OpenCLApi api = [] {
            OpenCLApi a;
            void *lib = open_first_library(kOpenCLLibraries);
            a.get_platforms = lookup_symbol<ClGetPlatformIDsFn>(lib, "clGetPlatformIDs");
            a.get_devices = lookup_symbol<ClGetDeviceIDsFn>(lib, "clGetDeviceIDs");
            a.get_info = lookup_symbol<ClGetDeviceInfoFn>(lib, "clGetDeviceInfo");
            return a;
        }();
        return api;
    }
};

#undef PGAS_DRIVER_API

// Dynamically queries the OpenCL runtime for compute units, workgroup thread limit, local
// shared memory, and clock rate, updating `hw.gpu` and `hw.memory_system` when a GPU is found.
void try_probe_opencl_device(HardwareProfile &hw) {
    const OpenCLApi &cl = OpenCLApi::instance();
    if (!cl.available()) {
        return;
    }
    using ClUint = OpenCLApi::ClUint;
    using ClUlong = OpenCLApi::ClUlong;
    using ClPlatformId = OpenCLApi::ClPlatformId;
    using ClDeviceId = OpenCLApi::ClDeviceId;
    const auto get_platforms = cl.get_platforms;
    const auto get_devices = cl.get_devices;
    const auto get_info = cl.get_info;

    constexpr ClUlong kClDeviceTypeGpu = 4ULL;
    constexpr ClUint kClMaxComputeUnits = 0x1002U;
    constexpr ClUint kClMaxWorkGroupSize = 0x1004U;
    constexpr ClUint kClMaxClockFreqMHz = 0x100CU;
    constexpr ClUint kClLocalMemSize = 0x1023U;

    ClUint num_plats = 0;
    if (get_platforms(0, nullptr, &num_plats) != 0 || num_plats == 0) {
        return;
    }
    std::vector<ClPlatformId> plats((std::min)(num_plats, ClUint{8}), nullptr);
    if (get_platforms(static_cast<ClUint>(plats.size()), plats.data(), &num_plats) != 0) {
        return;
    }

    ClDeviceId best_dev = nullptr;
    ClUint best_cus = 0;
    for (ClPlatformId plat : plats) {
        ClUint num_devs = 0;
        if (!plat || get_devices(plat, kClDeviceTypeGpu, 0, nullptr, &num_devs) != 0 || num_devs == 0) {
            continue;
        }
        std::vector<ClDeviceId> devs((std::min)(num_devs, ClUint{8}), nullptr);
        if (get_devices(plat, kClDeviceTypeGpu, static_cast<ClUint>(devs.size()), devs.data(), &num_devs) != 0) {
            continue;
        }
        for (ClDeviceId d : devs) {
            ClUint cus = 0;
            if (d && get_info(d, kClMaxComputeUnits, sizeof(cus), &cus, nullptr) == 0 && cus > best_cus) {
                best_cus = cus;
                best_dev = d;
            }
        }
    }

    if (!best_dev || best_cus == 0) {
        return;
    }

    hw.gpu.present = true;
    hw.gpu.compute_units = static_cast<int>(best_cus);

    size_t max_wg = 0;
    if (get_info(best_dev, kClMaxWorkGroupSize, sizeof(max_wg), &max_wg, nullptr) == 0 && max_wg >= 32) {
        hw.gpu.max_threads_per_threadgroup = static_cast<int>((std::min)(max_wg, size_t{1024}));
    }
    ClUlong local_mem = 0;
    if (get_info(best_dev, kClLocalMemSize, sizeof(local_mem), &local_mem, nullptr) == 0 && local_mem >= 16384) {
        hw.gpu.threadgroup_memory_bytes = local_mem;
    }
    ClUint clock_mhz = 0;
    if (get_info(best_dev, kClMaxClockFreqMHz, sizeof(clock_mhz), &clock_mhz, nullptr) == 0 && clock_mhz > 100) {
        const double gflops = static_cast<double>(best_cus) * kOpenCLFp32LanesPerComputeUnit * kFlopsPerFma *
                              (static_cast<double>(clock_mhz) * 1e-3);
        if (gflops > 50.0) {
            hw.memory_system.peak_fp32_gflops = gflops;
            hw.memory_system.ridge_point_flops_per_byte =
                hw.memory_system.peak_fp32_gflops / (std::max)(1.0, hw.memory_system.sustained_dram_bw_gbps);
        }
    }
}

#ifdef __APPLE__
// Reads the Apple GPU's `gpu-core-count` from the IORegistry (`AGXAccelerator`); 0 when unavailable.
// IOKit and CoreFoundation are loaded dynamically so the plugin does not link against them.
int query_apple_gpu_core_count() {
    static const int cached_cores = []() -> int {
        using CFTypeRef = const void *;
        using IOServiceMatchingFn = void *(*)(const char *);
        using IOServiceGetMatchingServiceFn = uint32_t (*)(uint32_t, const void *);
        using IORegistryEntryCreateCFPropertyFn = CFTypeRef (*)(uint32_t, CFTypeRef, const void *, uint32_t);
        using IOObjectReleaseFn = int (*)(uint32_t);
        using CFStringCreateWithCStringFn = CFTypeRef (*)(const void *, const char *, uint32_t);
        using CFGetTypeIDFn = unsigned long (*)(CFTypeRef);
        using CFNumberGetTypeIDFn = unsigned long (*)();
        using CFNumberGetValueFn = unsigned char (*)(CFTypeRef, long, void *);
        using CFReleaseFn = void (*)(CFTypeRef);
        constexpr uint32_t kCFStringEncodingUTF8 = 0x08000100;
        constexpr long kCFNumberSInt64Type = 4;

        void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY | RTLD_LOCAL);
        void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY | RTLD_LOCAL);
        if (!iokit || !cf) {
            return 0;
        }
        auto service_matching = reinterpret_cast<IOServiceMatchingFn>(dlsym(iokit, "IOServiceMatching"));
        auto get_matching_service = reinterpret_cast<IOServiceGetMatchingServiceFn>(dlsym(iokit, "IOServiceGetMatchingService"));
        auto create_property = reinterpret_cast<IORegistryEntryCreateCFPropertyFn>(dlsym(iokit, "IORegistryEntryCreateCFProperty"));
        auto object_release = reinterpret_cast<IOObjectReleaseFn>(dlsym(iokit, "IOObjectRelease"));
        auto string_create = reinterpret_cast<CFStringCreateWithCStringFn>(dlsym(cf, "CFStringCreateWithCString"));
        auto get_type_id = reinterpret_cast<CFGetTypeIDFn>(dlsym(cf, "CFGetTypeID"));
        auto number_type_id = reinterpret_cast<CFNumberGetTypeIDFn>(dlsym(cf, "CFNumberGetTypeID"));
        auto number_get_value = reinterpret_cast<CFNumberGetValueFn>(dlsym(cf, "CFNumberGetValue"));
        auto cf_release = reinterpret_cast<CFReleaseFn>(dlsym(cf, "CFRelease"));
        if (!service_matching || !get_matching_service || !create_property || !object_release || !string_create ||
            !get_type_id || !number_type_id || !number_get_value || !cf_release) {
            return 0;
        }

        // `IOServiceGetMatchingService` consumes the matching dictionary; port 0 is `kIOMainPortDefault`.
        const uint32_t service = get_matching_service(0, service_matching("AGXAccelerator"));
        if (service == 0) {
            return 0;
        }
        int64_t cores = 0;
        if (CFTypeRef key = string_create(nullptr, "gpu-core-count", kCFStringEncodingUTF8)) {
            if (CFTypeRef value = create_property(service, key, nullptr, 0)) {
                if (get_type_id(value) == number_type_id()) {
                    number_get_value(value, kCFNumberSInt64Type, &cores);
                }
                cf_release(value);
            }
            cf_release(key);
        }
        object_release(service);
        return cores > 0 ? static_cast<int>(cores) : 0;
    }();
    return cached_cores;
}

struct AppleMetalDeviceInfo {
    bool valid = false;
    uint64_t max_threadgroup_memory_bytes = 0;
    int max_threads_per_threadgroup = 0;
    bool unified_memory = false;
    bool dynamic_caching = false;  // `MTLGPUFamilyApple9`+ (M3/M4/M5+)
};

// Queries the default `MTLDevice` dynamically via `Metal.framework` and `libobjc` without link dependencies.
AppleMetalDeviceInfo query_apple_metal_device() {
    static const AppleMetalDeviceInfo cached = []() -> AppleMetalDeviceInfo {
        AppleMetalDeviceInfo info;
        void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY | RTLD_LOCAL);
        void *objc = dlopen("/usr/lib/libobjc.A.dylib", RTLD_LAZY | RTLD_LOCAL);
        if (!metal || !objc) {
            return info;
        }
        using SelGetUidFn = void *(*)(const char *);
        using CreateDevFn = void *(*)();
        using CopyDevsFn = void *(*)();
        auto sel_uid = reinterpret_cast<SelGetUidFn>(dlsym(objc, "sel_getUid"));
        void *msg_send = dlsym(objc, "objc_msgSend");
        auto create_dev = reinterpret_cast<CreateDevFn>(dlsym(metal, "MTLCreateSystemDefaultDevice"));
        if (!sel_uid || !msg_send || !create_dev) {
            return info;
        }

        void *dev = create_dev();
        if (!dev) {
            if (auto copy_devs = reinterpret_cast<CopyDevsFn>(dlsym(metal, "MTLCopyAllDevices"))) {
                if (void *arr = copy_devs()) {
                    using FirstObjFn = void *(*)(void *, void *);
                    dev = reinterpret_cast<FirstObjFn>(msg_send)(arr, sel_uid("firstObject"));
                }
            }
        }
        if (!dev) {
            return info;
        }

        using MsgU64Fn = uint64_t (*)(void *, void *);
        using MsgBoolFn = bool (*)(void *, void *);
        using MsgRespondsFn = bool (*)(void *, void *, void *);
        using MsgFamilyFn = bool (*)(void *, void *, long);

        auto responds = [&](const char *sel_name) -> bool {
            return reinterpret_cast<MsgRespondsFn>(msg_send)(dev, sel_uid("respondsToSelector:"), sel_uid(sel_name));
        };

        info.valid = true;
        if (responds("maxThreadgroupMemoryLength")) {
            info.max_threadgroup_memory_bytes =
                reinterpret_cast<MsgU64Fn>(msg_send)(dev, sel_uid("maxThreadgroupMemoryLength"));
        }
        if (responds("hasUnifiedMemory")) {
            info.unified_memory =
                reinterpret_cast<MsgBoolFn>(msg_send)(dev, sel_uid("hasUnifiedMemory"));
        }
        if (responds("supportsFamily:")) {
            // `MTLGPUFamilyApple9 = 1009` introduces hardware Dynamic Caching (M3/M4/M5+).
            info.dynamic_caching =
                reinterpret_cast<MsgFamilyFn>(msg_send)(dev, sel_uid("supportsFamily:"), 1009L);
        }
        if (responds("maxThreadsPerThreadgroup")) {
            struct MtlSize {
                uint64_t width;
                uint64_t height;
                uint64_t depth;
            };
#if defined(__aarch64__)
            using MsgSizeFn = MtlSize (*)(void *, void *);
            const MtlSize sz = reinterpret_cast<MsgSizeFn>(msg_send)(dev, sel_uid("maxThreadsPerThreadgroup"));
            if (sz.width >= 32) {
                info.max_threads_per_threadgroup = static_cast<int>((std::min)(sz.width, uint64_t{1024}));
            }
#elif defined(__x86_64__)
            if (void *stret = dlsym(objc, "objc_msgSend_stret")) {
                using StretSizeFn = void (*)(MtlSize *, void *, void *);
                MtlSize sz{0, 0, 0};
                reinterpret_cast<StretSizeFn>(stret)(&sz, dev, sel_uid("maxThreadsPerThreadgroup"));
                if (sz.width >= 32) {
                    info.max_threads_per_threadgroup = static_cast<int>((std::min)(sz.width, uint64_t{1024}));
                }
            }
#endif
        }
        return info;
    }();
    return cached;
}
#endif

// Refines Apple Silicon Metal GPU compute-unit, threadgroup/capability limits, and unified-memory
// roofline estimates from `MTLDevice` and the IORegistry GPU core count.
void refine_host_metal_profile(HardwareProfile &hw) {
#ifdef __APPLE__
    const AppleMetalDeviceInfo mtl = query_apple_metal_device();
    if (mtl.valid) {
        if (mtl.max_threadgroup_memory_bytes >= 16384) {
            hw.gpu.threadgroup_memory_bytes = mtl.max_threadgroup_memory_bytes;
        }
        if (mtl.max_threads_per_threadgroup >= 32) {
            hw.gpu.max_threads_per_threadgroup = mtl.max_threads_per_threadgroup;
        }
        hw.gpu.unified_memory = mtl.unified_memory;
        hw.gpu.dynamic_caching = mtl.dynamic_caching;
    }
    if (hw.arch_family == "arm64" && hw.core_topology.performance_cores > 0) {
        const int probed_gpu_cores = query_apple_gpu_core_count();
        const int est_gpu_cores =
            probed_gpu_cores > 0 ? probed_gpu_cores : (std::max)(8, hw.core_topology.performance_cores * 2);
        hw.gpu.compute_units = est_gpu_cores;
        if (!mtl.valid) {
            hw.gpu.unified_memory = true;
        }
        // Unified-memory bandwidth scales with the GPU core count across Apple Silicon tiers
        // (~10-15 GB/s peak per GPU core); ~11 GB/s per core is the sustained rate.
        hw.memory_system.sustained_dram_bw_gbps =
            probed_gpu_cores > 0 ?
                std::clamp(kAppleSustainedGbpsPerGpuCore * static_cast<double>(probed_gpu_cores), 60.0, 1000.0) :
                std::clamp(50.0 * static_cast<double>(hw.core_topology.performance_cores) / 2.0, 100.0, 800.0);
        hw.memory_system.peak_fp32_gflops = static_cast<double>(est_gpu_cores) * kAppleFp32LanesPerGpuCore * kFlopsPerFma * kAppleGpuGhz;
        hw.memory_system.ridge_point_flops_per_byte =
            hw.memory_system.peak_fp32_gflops / hw.memory_system.sustained_dram_bw_gbps;
    }
#else
    (void)hw;
#endif
}

// Applies optional `"core_topology"` JSON fields into `*out`.
void parse_core_topology_json(const std::map<std::string, JsonValue> &topo, CoreTopology *out) {
    json_read_int(topo, "core_topology", "performance_cores", 1, &out->performance_cores, kLabel);
    json_read_int(topo, "core_topology", "efficiency_cores", 0, &out->efficiency_cores, kLabel);
    json_read_int(topo, "core_topology", "smt_threads_per_core", 1, &out->smt_threads_per_core, kLabel);
    json_read_uint64(topo, "core_topology", "thread_stack_bytes", 65536, &out->thread_stack_bytes, kLabel);
    json_read_string(topo, "core_topology", "scheduler_policy", &out->scheduler_policy, kLabel);
    json_read_bool(topo, "core_topology", "heterogeneous_perf_cores", &out->heterogeneous_perf_cores, kLabel);
}

// Applies optional `"simd"` JSON fields into `*out`.
void parse_simd_info_json(const std::map<std::string, JsonValue> &simd, SimdInfo *out) {
    json_read_int(simd, "simd", "vector_bits", 8, &out->vector_bits, kLabel);
    json_read_bool(simd, "simd", "fp16_native", &out->fp16_native, kLabel);
    json_read_bool(simd, "simd", "dot_product_i8", &out->dot_product_i8, kLabel);
    json_read_int(simd, "simd", "num_vector_registers", 1, &out->num_vector_registers, kLabel);
}

// Applies optional `"cache_hierarchy"` JSON fields into `*out`, defaulting shared-cluster core count to `performance_cores`.
void parse_cache_hierarchy_json(const std::map<std::string, JsonValue> &cache,
                                int performance_cores,
                                CacheHierarchy *out) {
    json_read_uint64(cache, "cache_hierarchy", "l1d_bytes_per_core", 1, &out->l1d_bytes_per_core, kLabel);
    if (!json_read_uint64(cache, "cache_hierarchy", "l1d_set_stride_bytes", 64, &out->l1d_set_stride_bytes, kLabel)) {
        out->l1d_set_stride_bytes = (std::max)(uint64_t{4096}, out->l1d_bytes_per_core / 8ULL);
    }
    json_read_uint64(cache, "cache_hierarchy", "l2_bytes_per_core", 1, &out->l2_bytes_per_core, kLabel);
    json_read_bool(cache, "cache_hierarchy", "l2_shared_across_cluster", &out->l2_shared_across_cluster, kLabel);
    const bool has_cluster_cores =
        json_read_int(cache, "cache_hierarchy", "cores_per_l2_cluster", 1, &out->cores_per_l2_cluster, kLabel);
    if (!has_cluster_cores && out->l2_shared_across_cluster) {
        out->cores_per_l2_cluster = (std::max)(1, performance_cores);
    }
    json_read_uint64(cache, "cache_hierarchy", "slc_or_l3_bytes", 0, &out->slc_or_l3_bytes, kLabel);
    json_read_int(cache, "cache_hierarchy", "cache_line_bytes", 1, &out->cache_line_bytes, kLabel);
    json_read_int(cache, "cache_hierarchy", "tlb_entries", 1, &out->tlb_entries, kLabel);
    json_read_int(cache, "cache_hierarchy", "page_size_bytes", 1, &out->page_size_bytes, kLabel);
}

// Applies optional `"memory_system"` JSON fields into `*out`, deriving `ridge_point_flops_per_byte` when omitted.
void parse_memory_system_json(const std::map<std::string, JsonValue> *mem, MemorySystem *out) {
    bool has_explicit_ridge = false;
    if (mem != nullptr) {
        json_read_positive_double(*mem, "memory_system", "sustained_dram_bw_gbps", &out->sustained_dram_bw_gbps, kLabel);
        json_read_positive_double(*mem, "memory_system", "peak_fp32_gflops", &out->peak_fp32_gflops, kLabel);
        has_explicit_ridge = json_read_positive_double(
            *mem, "memory_system", "ridge_point_flops_per_byte", &out->ridge_point_flops_per_byte, kLabel);
        json_read_positive_double(*mem, "memory_system", "alloc_ns_per_byte", &out->alloc_ns_per_byte, kLabel);
        json_read_positive_double(*mem, "memory_system", "sustained_gops", &out->sustained_gops, kLabel);
        json_read_positive_double(*mem, "memory_system", "gpu_launch_ns", &out->gpu_launch_ns, kLabel);
        json_read_positive_double(*mem, "memory_system", "measured_dram_bw_gbps", &out->measured_dram_bw_gbps, kLabel);
    }
    if (!has_explicit_ridge && out->sustained_dram_bw_gbps > 0.0) {
        out->ridge_point_flops_per_byte = out->peak_fp32_gflops / out->sustained_dram_bw_gbps;
    }
}

// Applies optional `"gpu"` JSON fields into `*out`.
void parse_gpu_info_json(const std::map<std::string, JsonValue> &gpu, GPUInfo *out) {
    json_read_bool(gpu, "gpu", "present", &out->present, kLabel);
    json_read_int(gpu, "gpu", "compute_units", 0, &out->compute_units, kLabel);
    json_read_int(gpu, "gpu", "warp_or_simdgroup_width", 1, &out->warp_or_simdgroup_width, kLabel);
    json_read_int(gpu, "gpu", "max_threads_per_threadgroup", 1, &out->max_threads_per_threadgroup, kLabel);
    json_read_int(gpu, "gpu", "max_threadgroup_dim_z", 1, &out->max_threadgroup_dim_z, kLabel);
    json_read_int(gpu, "gpu", "max_threads_per_sm", 1, &out->max_threads_per_sm, kLabel);
    json_read_int(gpu, "gpu", "max_blocks_per_sm", 1, &out->max_blocks_per_sm, kLabel);
    json_read_int(gpu, "gpu", "registers_per_sm", 1, &out->registers_per_sm, kLabel);
    json_read_uint64(gpu, "gpu", "threadgroup_memory_bytes", 0, &out->threadgroup_memory_bytes, kLabel);
    json_read_int(gpu, "gpu", "max_registers_per_thread", 1, &out->max_registers_per_thread, kLabel);
    json_read_int(gpu, "gpu", "max_vector_load_bytes", 1, &out->max_vector_load_bytes, kLabel);
    json_read_int(gpu, "gpu", "max_vector_lanes", 1, &out->max_vector_lanes, kLabel);
    json_read_int(gpu, "gpu", "shared_memory_banks", 1, &out->shared_memory_banks, kLabel);
    json_read_int(gpu, "gpu", "shared_bank_width_bytes", 1, &out->shared_bank_width_bytes, kLabel);
    json_read_bool(gpu, "gpu", "unified_memory", &out->unified_memory, kLabel);
    json_read_bool(gpu, "gpu", "dynamic_caching", &out->dynamic_caching, kLabel);
    json_read_bool(gpu, "gpu", "supports_fp64", &out->supports_fp64, kLabel);
    json_read_bool(gpu, "gpu", "supports_int64", &out->supports_int64, kLabel);
}

}  // namespace

HardwareProfile HardwareProfile::load_from_json_file(const std::string &path) {
    user_assert(!path.empty())
        << "ProfileGuided: HardwareProfile JSON file path is empty\n";
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    user_assert(ifs.is_open() && ifs.good())
        << "ProfileGuided: failed to open HardwareProfile JSON file '" << path << "'\n";
    std::ostringstream contents;
    contents << ifs.rdbuf();
    user_assert(!ifs.bad())
        << "ProfileGuided: I/O error reading HardwareProfile JSON file '" << path << "'\n";
    return parse_json(contents.str());
}

HardwareProfile HardwareProfile::parse_json(const std::string &json_text) {
    JsonParser parser(json_text, kLabel);
    JsonValue root_val = parser.parse_root_object();
    const auto &root = root_val.object_val;

    HardwareProfile hp;
    json_read_string(root, "", "arch_family", &hp.arch_family, kLabel);

    if (const auto *topo = json_find_object(root, "core_topology", kLabel)) {
        parse_core_topology_json(*topo, &hp.core_topology);
    }
    if (const auto *simd = json_find_object(root, "simd", kLabel)) {
        parse_simd_info_json(*simd, &hp.simd);
    }
    if (const auto *cache = json_find_object(root, "cache_hierarchy", kLabel)) {
        parse_cache_hierarchy_json(*cache, hp.core_topology.performance_cores, &hp.cache_hierarchy);
    }
    parse_memory_system_json(json_find_object(root, "memory_system", kLabel), &hp.memory_system);
    if (const auto *gpu = json_find_object(root, "gpu", kLabel)) {
        parse_gpu_info_json(*gpu, &hp.gpu);
    }

    return hp;
}

HardwareProfile HardwareProfile::probe_for_target(const Target &target, bool allow_host_probe_flag) {
    const Target resolved = target.with_implied_features();

    HardwareProfile hw;
    hw.arch_family = arch_family_for_target(resolved);
    hw.simd = probe_simd_from_target(resolved);
    apply_target_cpu_defaults(resolved, hw);

    const Target host = get_host_target();
    const bool matches_host = (resolved.arch != Target::ArchUnknown &&
                               resolved.os != Target::OSUnknown &&
                               resolved.arch == host.arch &&
                               resolved.os == host.os &&
                               (resolved.bits == 0 || resolved.bits == host.bits));
    const bool allow_host_probe = matches_host && allow_host_probe_flag;

    if (allow_host_probe) {
        probe_host_cpu_into(hw);
    }

    compute_cpu_memory_system_defaults(resolved, hw);

    if (resolved.has_gpu_feature()) {
        apply_gpu_api_defaults(resolved, hw);
        if (allow_host_probe) {
            if (resolved.has_feature(Target::CUDA)) {
                try_probe_cuda_device(hw);
            } else if (resolved.has_feature(Target::OpenCL)) {
                try_probe_opencl_device(hw);
            } else if (resolved.has_feature(Target::Metal)) {
                refine_host_metal_profile(hw);
            } else if (resolved.has_feature(Target::Vulkan) ||
                       resolved.has_feature(Target::D3D12Compute)) {
                // Refine compute-unit & clock estimates via CUDA/OpenCL driver probe when present on host.
                try_probe_cuda_device(hw);
                if (hw.gpu.compute_units <= 36) {
                    try_probe_opencl_device(hw);
                }
                hw.gpu.threadgroup_memory_bytes = (std::min)(hw.gpu.threadgroup_memory_bytes, kPortableShaderSharedBytes);
            }
        }
    }

    return hw;
}

std::string HardwareProfile::to_json() const {
    JsonWriter w;
    w.begin_object().field("arch_family", arch_family);

    w.key("core_topology").begin_object();
    w.field("performance_cores", core_topology.performance_cores)
        .field("efficiency_cores", core_topology.efficiency_cores)
        .field("smt_threads_per_core", core_topology.smt_threads_per_core)
        .field("thread_stack_bytes", core_topology.thread_stack_bytes)
        .field("scheduler_policy", core_topology.scheduler_policy);
    if (core_topology.heterogeneous_perf_cores) {
        w.field("heterogeneous_perf_cores", true);
    }
    w.end_object();

    w.key("simd").begin_object();
    w.field("vector_bits", simd.vector_bits)
        .field("fp16_native", simd.fp16_native)
        .field("dot_product_i8", simd.dot_product_i8)
        .field("num_vector_registers", simd.num_vector_registers);
    w.end_object();

    w.key("cache_hierarchy").begin_object();
    w.field("l1d_bytes_per_core", cache_hierarchy.l1d_bytes_per_core)
        .field("l1d_set_stride_bytes", cache_hierarchy.l1d_set_stride_bytes)
        .field("l2_bytes_per_core", cache_hierarchy.l2_bytes_per_core)
        .field("l2_shared_across_cluster", cache_hierarchy.l2_shared_across_cluster)
        .field("cores_per_l2_cluster", cache_hierarchy.cores_per_l2_cluster)
        .field("slc_or_l3_bytes", cache_hierarchy.slc_or_l3_bytes)
        .field("cache_line_bytes", cache_hierarchy.cache_line_bytes)
        .field("tlb_entries", cache_hierarchy.tlb_entries)
        .field("page_size_bytes", cache_hierarchy.page_size_bytes);
    w.end_object();

    w.key("memory_system").begin_object();
    w.field("sustained_dram_bw_gbps", memory_system.sustained_dram_bw_gbps)
        .field("peak_fp32_gflops", memory_system.peak_fp32_gflops)
        .field("ridge_point_flops_per_byte", memory_system.ridge_point_flops_per_byte);
    // Measured costs are written only when known (the reader requires positive values).
    if (memory_system.alloc_ns_per_byte > 0.0) {
        w.field("alloc_ns_per_byte", memory_system.alloc_ns_per_byte);
    }
    if (memory_system.sustained_gops > 0.0) {
        w.field("sustained_gops", memory_system.sustained_gops);
    }
    if (memory_system.gpu_launch_ns > 0.0) {
        w.field("gpu_launch_ns", memory_system.gpu_launch_ns);
    }
    if (memory_system.measured_dram_bw_gbps > 0.0) {
        w.field("measured_dram_bw_gbps", memory_system.measured_dram_bw_gbps);
    }
    w.end_object();

    w.key("gpu").begin_object();
    w.field("present", gpu.present)
        .field("compute_units", gpu.compute_units)
        .field("warp_or_simdgroup_width", gpu.warp_or_simdgroup_width)
        .field("max_threads_per_threadgroup", gpu.max_threads_per_threadgroup)
        .field("threadgroup_memory_bytes", gpu.threadgroup_memory_bytes)
        .field("max_registers_per_thread", gpu.max_registers_per_thread)
        .field("max_vector_load_bytes", gpu.max_vector_load_bytes)
        .field("max_vector_lanes", gpu.max_vector_lanes)
        .field("shared_memory_banks", gpu.shared_memory_banks)
        .field("shared_bank_width_bytes", gpu.shared_bank_width_bytes);
    if (gpu.max_threadgroup_dim_z > 0 && gpu.max_threadgroup_dim_z != 64) {
        w.field("max_threadgroup_dim_z", gpu.max_threadgroup_dim_z);
    }
    if (gpu.max_threads_per_sm > 0 && gpu.max_threads_per_sm != 1536) {
        w.field("max_threads_per_sm", gpu.max_threads_per_sm);
    }
    if (gpu.max_blocks_per_sm > 0 && gpu.max_blocks_per_sm != 16) {
        w.field("max_blocks_per_sm", gpu.max_blocks_per_sm);
    }
    if (gpu.registers_per_sm > 0 && gpu.registers_per_sm != 65536) {
        w.field("registers_per_sm", gpu.registers_per_sm);
    }
    if (gpu.unified_memory) {
        w.field("unified_memory", true);
    }
    if (gpu.dynamic_caching) {
        w.field("dynamic_caching", true);
    }
    if (gpu.supports_fp64) {
        w.field("supports_fp64", true);
    }
    if (gpu.supports_int64) {
        w.field("supports_int64", true);
    }
    w.end_object();

    w.end_object();
    return w.str() + "\n";
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
