#include "HardwareProfile.h"

#include "JsonParser.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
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
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {
namespace {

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
        } else if (t.sme_streaming_vector_bits() > 0) {
            simd.vector_bits = t.sme_streaming_vector_bits();
            simd.num_vector_registers = 32;
        } else if (t.vector_bits > 0 && t.features_any_of({Target::SVE, Target::SVE2})) {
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

void apply_target_cpu_defaults(const Target &t, HardwareProfile &hw) {
    switch (t.arch) {
    case Target::X86: {
        const bool is_avx512 = (hw.simd.vector_bits >= 512);
        hw.core_topology.performance_cores = is_avx512 ? 8 : 4;
        hw.core_topology.efficiency_cores = 0;
        hw.core_topology.smt_threads_per_core = 2;
        hw.cache_hierarchy.l1d_bytes_per_core = is_avx512 ? 49152ULL : 32768ULL;
        hw.cache_hierarchy.l2_bytes_per_core = 1048576ULL;
        hw.cache_hierarchy.l2_shared_across_cluster = false;
        hw.cache_hierarchy.cores_per_l2_cluster = 1;
        hw.cache_hierarchy.slc_or_l3_bytes = is_avx512 ? 16777216ULL : 8388608ULL;
        hw.cache_hierarchy.cache_line_bytes = 64;
        hw.cache_hierarchy.tlb_entries = 1024;
        hw.cache_hierarchy.page_size_bytes = 4096;
        break;
    }
    case Target::ARM: {
        if (t.os == Target::MacOS || t.os == Target::IOS) {
            hw.core_topology.performance_cores = (t.os == Target::MacOS) ? 6 : 2;
            hw.core_topology.efficiency_cores = 4;
            hw.core_topology.smt_threads_per_core = 1;
            hw.cache_hierarchy.l1d_bytes_per_core = 65536ULL;
            hw.cache_hierarchy.l2_bytes_per_core = 4194304ULL;
            hw.cache_hierarchy.l2_shared_across_cluster = true;
            hw.cache_hierarchy.cores_per_l2_cluster = hw.core_topology.performance_cores;
            hw.cache_hierarchy.slc_or_l3_bytes = 16777216ULL;
            hw.cache_hierarchy.cache_line_bytes = 128;
            hw.cache_hierarchy.tlb_entries = 1024;
            hw.cache_hierarchy.page_size_bytes = 16384;
        } else {
            hw.core_topology.performance_cores = 4;
            hw.core_topology.efficiency_cores = (t.os == Target::Android) ? 4 : 0;
            hw.core_topology.smt_threads_per_core = 1;
            hw.cache_hierarchy.l1d_bytes_per_core = 65536ULL;
            hw.cache_hierarchy.l2_bytes_per_core = 524288ULL;
            hw.cache_hierarchy.l2_shared_across_cluster = false;
            hw.cache_hierarchy.cores_per_l2_cluster = 1;
            hw.cache_hierarchy.slc_or_l3_bytes = 4194304ULL;
            hw.cache_hierarchy.cache_line_bytes = 64;
            hw.cache_hierarchy.tlb_entries = 1024;
            hw.cache_hierarchy.page_size_bytes = 4096;
        }
        break;
    }
    case Target::WebAssembly: {
        hw.core_topology.performance_cores = t.has_feature(Target::WasmThreads) ? 4 : 1;
        hw.core_topology.efficiency_cores = 0;
        hw.core_topology.smt_threads_per_core = 1;
        hw.cache_hierarchy.l1d_bytes_per_core = 32768ULL;
        hw.cache_hierarchy.l2_bytes_per_core = 524288ULL;
        hw.cache_hierarchy.l2_shared_across_cluster = false;
        hw.cache_hierarchy.cores_per_l2_cluster = 1;
        hw.cache_hierarchy.slc_or_l3_bytes = 4194304ULL;
        hw.cache_hierarchy.cache_line_bytes = 64;
        hw.cache_hierarchy.tlb_entries = 1024;
        hw.cache_hierarchy.page_size_bytes = 4096;
        break;
    }
    case Target::Hexagon: {
        hw.core_topology.performance_cores = 4;
        hw.core_topology.efficiency_cores = 0;
        hw.core_topology.smt_threads_per_core = 1;
        hw.cache_hierarchy.l1d_bytes_per_core = 32768ULL;
        hw.cache_hierarchy.l2_bytes_per_core = 1048576ULL;
        hw.cache_hierarchy.l2_shared_across_cluster = true;
        hw.cache_hierarchy.cores_per_l2_cluster = 4;
        hw.cache_hierarchy.slc_or_l3_bytes = 2097152ULL;
        hw.cache_hierarchy.cache_line_bytes = 64;
        hw.cache_hierarchy.tlb_entries = 512;
        hw.cache_hierarchy.page_size_bytes = 4096;
        break;
    }
    case Target::RISCV:
    case Target::POWERPC:
    case Target::ArchUnknown:
        break;
    }
}

#ifdef _WIN32

int popcount_u64(uint64_t x) {
    int count = 0;
    while (x != 0) {
        x &= (x - 1);
        ++count;
    }
    return count;
}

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
    BYTE max_eff_class = 0;
    BYTE min_eff_class = 255;

    DWORD core_buf_bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &core_buf_bytes);
    if (core_buf_bytes > 0) {
        std::vector<uint64_t> aligned_buf((core_buf_bytes + sizeof(uint64_t) - 1) / sizeof(uint64_t), 0);
        auto *raw_ptr = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(aligned_buf.data());
        if (GetLogicalProcessorInformationEx(RelationProcessorCore, raw_ptr, &core_buf_bytes)) {
            const auto *bytes = reinterpret_cast<const uint8_t *>(aligned_buf.data());
            DWORD offset = 0;
            while (offset + sizeof(LOGICAL_PROCESSOR_RELATIONSHIP) + sizeof(DWORD) <= core_buf_bytes) {
                const auto *info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(bytes + offset);
                if (info->Size == 0 || offset + info->Size > core_buf_bytes) {
                    break;
                }
                if (info->Relationship == RelationProcessorCore) {
                    const PROCESSOR_RELATIONSHIP &pr = info->Processor;
                    int threads = 0;
                    WORD primary_group = 0;
                    uint64_t primary_mask = 0;
                    for (WORD g = 0; g < pr.GroupCount; ++g) {
                        uint64_t m = static_cast<uint64_t>(pr.GroupMask[g].Mask);
                        threads += popcount_u64(m);
                        if (g == 0) {
                            primary_group = pr.GroupMask[g].Group;
                            primary_mask = m;
                        }
                    }
                    if (threads <= 0) {
                        threads = 1;
                    }
                    max_eff_class = std::max(max_eff_class, pr.EfficiencyClass);
                    min_eff_class = std::min(min_eff_class, pr.EfficiencyClass);
                    cores.push_back({primary_group, primary_mask, pr.EfficiencyClass, threads});
                }
                offset += info->Size;
            }
        }
    }

    if (!cores.empty()) {
        int p_cores = 0;
        int e_cores = 0;
        int max_p_smt = 1;
        for (const auto &c : cores) {
            if (max_eff_class == min_eff_class || c.efficiency_class == max_eff_class) {
                ++p_cores;
                max_p_smt = std::max(max_p_smt, c.logical_threads);
            } else {
                ++e_cores;
            }
        }
        out.core_topology.performance_cores = std::max(1, p_cores);
        out.core_topology.efficiency_cores = std::max(0, e_cores);
        out.core_topology.smt_threads_per_core = max_p_smt;
        out.valid = true;
    } else if (sys_info.dwNumberOfProcessors > 0) {
        out.core_topology.performance_cores = static_cast<int>(sys_info.dwNumberOfProcessors);
        out.core_topology.efficiency_cores = 0;
        out.core_topology.smt_threads_per_core = 1;
        out.valid = true;
    }

    DWORD cache_buf_bytes = 0;
    GetLogicalProcessorInformationEx(RelationCache, nullptr, &cache_buf_bytes);
    if (cache_buf_bytes > 0) {
        std::vector<uint64_t> aligned_buf((cache_buf_bytes + sizeof(uint64_t) - 1) / sizeof(uint64_t), 0);
        auto *raw_ptr = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(aligned_buf.data());
        if (GetLogicalProcessorInformationEx(RelationCache, raw_ptr, &cache_buf_bytes)) {
            const auto *bytes = reinterpret_cast<const uint8_t *>(aligned_buf.data());
            DWORD offset = 0;
            uint64_t best_l1d = 0;
            bool best_l1d_is_p = false;
            uint64_t best_l2 = 0;
            int best_l2_cluster_cores = 1;
            bool best_l2_is_p = false;
            uint64_t total_l3 = 0;

            while (offset + sizeof(LOGICAL_PROCESSOR_RELATIONSHIP) + sizeof(DWORD) <= cache_buf_bytes) {
                const auto *info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(bytes + offset);
                if (info->Size == 0 || offset + info->Size > cache_buf_bytes) {
                    break;
                }
                if (info->Relationship == RelationCache) {
                    const CACHE_RELATIONSHIP &cr = info->Cache;
                    if (cr.Type == CacheData || cr.Type == CacheUnified) {
                        WORD cg = cr.GroupMask.Group;
                        uint64_t cm = static_cast<uint64_t>(cr.GroupMask.Mask);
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
                            int logical_in_mask = popcount_u64(cm);
                            int smt = std::max(1, out.core_topology.smt_threads_per_core);
                            sharing_cores = std::max(1, logical_in_mask / smt);
                        }

                        if (cr.LineSize > 0 && (cr.Level == 1 || cr.Level == 2)) {
                            if (overlaps_p_core || out.cache_hierarchy.cache_line_bytes <= 0) {
                                out.cache_hierarchy.cache_line_bytes = static_cast<int>(cr.LineSize);
                            }
                        }

                        const uint64_t sz = static_cast<uint64_t>(cr.CacheSize);
                        if (cr.Level == 1 && sz > 0) {
                            if ((overlaps_p_core && !best_l1d_is_p) ||
                                (overlaps_p_core == best_l1d_is_p && sz > best_l1d)) {
                                best_l1d = sz;
                                best_l1d_is_p = overlaps_p_core;
                            }
                        } else if (cr.Level == 2 && sz > 0) {
                            if ((overlaps_p_core && !best_l2_is_p) ||
                                (overlaps_p_core == best_l2_is_p && sz > best_l2)) {
                                best_l2 = sz;
                                best_l2_cluster_cores = sharing_cores;
                                best_l2_is_p = overlaps_p_core;
                            }
                        } else if (cr.Level == 3 && sz > 0) {
                            total_l3 += sz;
                        }
                    }
                }
                offset += info->Size;
            }

            if (best_l1d > 0) {
                out.cache_hierarchy.l1d_bytes_per_core = best_l1d;
            }
            if (best_l2 > 0) {
                out.cache_hierarchy.l2_bytes_per_core = best_l2;
                out.cache_hierarchy.l2_shared_across_cluster = (best_l2_cluster_cores > 1);
                out.cache_hierarchy.cores_per_l2_cluster = std::max(1, best_l2_cluster_cores);
            }
            if (total_l3 > 0) {
                out.cache_hierarchy.slc_or_l3_bytes = total_l3;
            }
        }
    }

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

void probe_host_cpu_into(HardwareProfile &hw) {
    int64_t perf0 = 0;
    int64_t perf1 = 0;
    int64_t phys_cpu = 0;
    int64_t logical_cpu = 0;

    const bool has_perf0 = sysctl_read_i64("hw.perflevel0.physicalcpu", &perf0) && perf0 > 0;
    const bool has_perf1 = sysctl_read_i64("hw.perflevel1.physicalcpu", &perf1) && perf1 >= 0;
    const bool has_phys = sysctl_read_i64("hw.physicalcpu", &phys_cpu) && phys_cpu > 0;
    const bool has_logical = sysctl_read_i64("hw.logicalcpu", &logical_cpu) && logical_cpu > 0;

    if (has_perf0) {
        hw.core_topology.performance_cores = static_cast<int>(perf0);
        hw.core_topology.efficiency_cores = has_perf1 ? static_cast<int>(perf1) : 0;
    } else if (has_phys) {
        hw.core_topology.performance_cores = static_cast<int>(phys_cpu);
        hw.core_topology.efficiency_cores = 0;
    }

    if (has_phys && has_logical && logical_cpu >= phys_cpu) {
        hw.core_topology.smt_threads_per_core =
            std::max(1, static_cast<int>(logical_cpu / phys_cpu));
    }

    int64_t val = 0;
    if ((sysctl_read_i64("hw.perflevel0.l1dcachesize", &val) && val > 0) ||
        (sysctl_read_i64("hw.l1dcachesize", &val) && val > 0)) {
        hw.cache_hierarchy.l1d_bytes_per_core = static_cast<uint64_t>(val);
    }

    if ((sysctl_read_i64("hw.perflevel0.l2cachesize", &val) && val > 0) ||
        (sysctl_read_i64("hw.l2cachesize", &val) && val > 0)) {
        hw.cache_hierarchy.l2_bytes_per_core = static_cast<uint64_t>(val);
    }

    int64_t cpus_per_l2 = 0;
    if (sysctl_read_i64("hw.perflevel0.cpusperl2", &cpus_per_l2) && cpus_per_l2 > 0) {
        hw.cache_hierarchy.l2_shared_across_cluster = (cpus_per_l2 > 1);
        hw.cache_hierarchy.cores_per_l2_cluster = static_cast<int>(cpus_per_l2);
    } else if (has_perf0 && hw.arch_family == "arm64") {
        hw.cache_hierarchy.l2_shared_across_cluster = (hw.core_topology.performance_cores > 1);
        hw.cache_hierarchy.cores_per_l2_cluster = std::max(1, hw.core_topology.performance_cores);
    }

    if (sysctl_read_i64("hw.l3cachesize", &val) && val > 0) {
        hw.cache_hierarchy.slc_or_l3_bytes = static_cast<uint64_t>(val);
    } else if (hw.arch_family == "arm64") {
        hw.cache_hierarchy.slc_or_l3_bytes =
            std::max<uint64_t>(16777216ULL, hw.cache_hierarchy.l2_bytes_per_core * 2ULL);
    }

    if (sysctl_read_i64("hw.cachelinesize", &val) && val > 0) {
        hw.cache_hierarchy.cache_line_bytes = static_cast<int>(val);
    }
    if (sysctl_read_i64("hw.pagesize", &val) && val > 0) {
        hw.cache_hierarchy.page_size_bytes = static_cast<int>(val);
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
            hw.core_topology.performance_cores = std::max(1, p_logical / smt);
            hw.core_topology.efficiency_cores = std::max(0, e_logical);
        }
    } else if (online_cpus > 0) {
        hw.core_topology.performance_cores = std::max(1, static_cast<int>(online_cpus) / smt);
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
        if (read_trimmed_sysfs_line(base + "/type", &type_str)) {
            if (type_str == "Instruction") {
                continue;
            }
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
                shared_cores = std::max(1, shared_logical / smt);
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
}

#else

void probe_host_cpu_into(HardwareProfile &) {
}

#endif

void compute_cpu_memory_system_defaults(const Target &t, HardwareProfile &hw) {
    const int p_cores = std::max(1, hw.core_topology.performance_cores);
    const int e_cores = std::max(0, hw.core_topology.efficiency_cores);
    const double active_core_equiv =
        (hw.core_topology.scheduler_policy == "all_cores") ?
            (static_cast<double>(p_cores) + 0.5 * static_cast<double>(e_cores)) :
            static_cast<double>(p_cores);
    const int total_physical_cores = p_cores + e_cores;
    const double fp32_lanes = std::max(1.0, static_cast<double>(hw.simd.vector_bits) / 32.0);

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

void apply_gpu_api_defaults(const Target &t, HardwareProfile &hw) {
    hw.gpu.present = true;

    if (t.has_feature(Target::CUDA)) {
        const int cc = t.get_cuda_capability_lower_bound();
        const int major = (cc >= 30) ? (cc / 10) : 7;
        const int minor = (cc >= 30) ? (cc % 10) : 5;
        hw.gpu.compute_units = (cc >= 80) ? 68 : 40;
        hw.gpu.warp_or_simdgroup_width = 32;
        hw.gpu.max_threads_per_threadgroup = 1024;
        hw.gpu.threadgroup_memory_bytes = 49152ULL;
        hw.gpu.max_registers_per_thread = (major == 3 && minor == 0) ? 63 : 255;

        const double cores_per_sm = static_cast<double>(cuda_fp32_cores_per_sm(major, minor));
        hw.memory_system.sustained_dram_bw_gbps = (cc >= 80) ? 600.0 : 360.0;
        hw.memory_system.peak_fp32_gflops =
            static_cast<double>(hw.gpu.compute_units) * cores_per_sm * 2.0 * 1.7;
    } else if (t.has_feature(Target::Metal)) {
        hw.gpu.compute_units = (t.os == Target::IOS) ? 6 : 16;
        hw.gpu.warp_or_simdgroup_width = 32;
        hw.gpu.max_threads_per_threadgroup = 1024;
        hw.gpu.threadgroup_memory_bytes = 32768ULL;
        hw.gpu.max_registers_per_thread = 128;
        hw.memory_system.sustained_dram_bw_gbps = (t.os == Target::IOS) ? 68.0 : 150.0;
        hw.memory_system.peak_fp32_gflops =
            static_cast<double>(hw.gpu.compute_units) * 128.0 * 2.0 * 1.3;
    } else if (t.has_feature(Target::Vulkan)) {
        hw.gpu.compute_units = 32;
        hw.gpu.warp_or_simdgroup_width = 32;
        hw.gpu.max_threads_per_threadgroup = 1024;
        hw.gpu.threadgroup_memory_bytes = 32768ULL;
        hw.gpu.max_registers_per_thread = 128;
        hw.memory_system.sustained_dram_bw_gbps = 320.0;
        hw.memory_system.peak_fp32_gflops = 8192.0;
    } else if (t.has_feature(Target::D3D12Compute)) {
        hw.gpu.compute_units = 36;
        hw.gpu.warp_or_simdgroup_width = 32;
        hw.gpu.max_threads_per_threadgroup = 1024;
        hw.gpu.threadgroup_memory_bytes = 32768ULL;
        hw.gpu.max_registers_per_thread = 128;
        hw.memory_system.sustained_dram_bw_gbps = 360.0;
        hw.memory_system.peak_fp32_gflops = 9216.0;
    } else if (t.has_feature(Target::OpenCL)) {
        hw.gpu.compute_units = 24;
        hw.gpu.warp_or_simdgroup_width = 32;
        hw.gpu.max_threads_per_threadgroup = 512;
        hw.gpu.threadgroup_memory_bytes = 32768ULL;
        hw.gpu.max_registers_per_thread = 128;
        hw.memory_system.sustained_dram_bw_gbps = 240.0;
        hw.memory_system.peak_fp32_gflops = 4096.0;
    } else if (t.has_feature(Target::WebGPU)) {
        hw.gpu.compute_units = 16;
        hw.gpu.warp_or_simdgroup_width = 32;
        hw.gpu.max_threads_per_threadgroup = 256;
        hw.gpu.threadgroup_memory_bytes = 16384ULL;
        hw.gpu.max_registers_per_thread = 128;
        hw.memory_system.sustained_dram_bw_gbps = 160.0;
        hw.memory_system.peak_fp32_gflops = 2048.0;
    }

    hw.memory_system.ridge_point_flops_per_byte =
        hw.memory_system.peak_fp32_gflops / hw.memory_system.sustained_dram_bw_gbps;
}

#if defined(_WIN32) && !defined(_WIN64)
#define PGAS_CUDAAPI __stdcall
#else
#define PGAS_CUDAAPI
#endif

struct CudaDriverApi {
    using CuResult = int;
    using CuDevice = int;
    using CuInitFn = CuResult(PGAS_CUDAAPI *)(unsigned int);
    using CuDeviceGetCountFn = CuResult(PGAS_CUDAAPI *)(int *);
    using CuDeviceGetFn = CuResult(PGAS_CUDAAPI *)(CuDevice *, int);
    using CuDeviceGetAttributeFn = CuResult(PGAS_CUDAAPI *)(int *, int, CuDevice);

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
#ifdef _WIN32
        HMODULE mod = LoadLibraryA("nvcuda.dll");
        if (!mod) {
            return api;
        }
        auto sym = [mod](const char *name) -> void * {
            return reinterpret_cast<void *>(GetProcAddress(mod, name));
        };
#elif defined(__linux__) || defined(__APPLE__)
        void *mod = nullptr;
        const char *candidates[] = {
#ifdef __APPLE__
            "libcuda.dylib",
            "/Library/Frameworks/CUDA.framework/CUDA",
#else
            "libcuda.so.1",
            "libcuda.so",
#endif
        };
        for (const char *lib_name : candidates) {
            mod = dlopen(lib_name, RTLD_LAZY | RTLD_LOCAL);
            if (mod) {
                break;
            }
        }
        if (!mod) {
            return api;
        }
        auto sym = [mod](const char *name) -> void * {
            return dlsym(mod, name);
        };
#else
        auto sym = [](const char *) -> void * {
            return nullptr;
        };
#endif

        api.cu_init = reinterpret_cast<CuInitFn>(sym("cuInit"));
        api.cu_device_get_count = reinterpret_cast<CuDeviceGetCountFn>(sym("cuDeviceGetCount"));
        api.cu_device_get = reinterpret_cast<CuDeviceGetFn>(sym("cuDeviceGet"));
        api.cu_device_get_attribute = reinterpret_cast<CuDeviceGetAttributeFn>(sym("cuDeviceGetAttribute"));

        if (api.cu_init && api.cu_device_get && api.cu_device_get_attribute) {
            if (api.cu_init(0) == 0) {
                api.available = true;
            }
        }
        return api;
    }
};

void try_probe_cuda_device(HardwareProfile &hw) {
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

    const CudaDriverApi &cuda = CudaDriverApi::instance();
    if (!cuda.available) {
        return;
    }

    int ordinal = 0;
    std::string gpu_env = get_env_variable("HL_GPU_DEVICE");
    if (!gpu_env.empty()) {
        ordinal = std::max(0, std::atoi(gpu_env.c_str()));
    } else if (cuda.cu_device_get_count) {
        int count = 0;
        if (cuda.cu_device_get_count(&count) == 0 && count > 1) {
            int best_sms = -1;
            for (int i = 0; i < count; ++i) {
                CudaDriverApi::CuDevice candidate_dev = 0;
                int sms = 0;
                if (cuda.cu_device_get(&candidate_dev, i) == 0 &&
                    cuda.cu_device_get_attribute(&sms, kCuAttrMultiprocessorCount, candidate_dev) == 0 &&
                    sms >= best_sms) {
                    best_sms = sms;
                    ordinal = i;
                }
            }
        }
    }

    CudaDriverApi::CuDevice dev = 0;
    if (cuda.cu_device_get(&dev, ordinal) != 0) {
        return;
    }

    auto query_attr = [&](int attr, int *val) -> bool {
        return cuda.cu_device_get_attribute(val, attr, dev) == 0;
    };

    int sm_count = 0;
    if (query_attr(kCuAttrMultiprocessorCount, &sm_count) && sm_count > 0) {
        hw.gpu.compute_units = sm_count;
    }

    int warp_size = 0;
    if (query_attr(kCuAttrWarpSize, &warp_size) && warp_size > 0) {
        hw.gpu.warp_or_simdgroup_width = warp_size;
    }

    int max_threads = 0;
    if (query_attr(kCuAttrMaxThreadsPerBlock, &max_threads) && max_threads > 0) {
        hw.gpu.max_threads_per_threadgroup = max_threads;
    }

    // Halide's CUDA runtime launches kernels with standard per-block shared memory
    // without calling cuFuncSetAttribute(MAX_DYNAMIC_SHARED_SIZE_BYTES), so prefer
    // the default per-block limit and fall back to opt-in if needed.
    int shared_mem_default = 0;
    int shared_mem_optin = 0;
    const bool has_default_smem = query_attr(kCuAttrMaxSharedMemPerBlock, &shared_mem_default) && shared_mem_default > 0;
    const bool has_optin_smem = query_attr(kCuAttrMaxSharedMemPerBlockOptin, &shared_mem_optin) && shared_mem_optin > 0;
    if (has_default_smem) {
        hw.gpu.threadgroup_memory_bytes = static_cast<uint64_t>(shared_mem_default);
    } else if (has_optin_smem) {
        hw.gpu.threadgroup_memory_bytes = static_cast<uint64_t>(shared_mem_optin);
    }

    int cc_major = 7;
    int cc_minor = 5;
    query_attr(kCuAttrComputeCapabilityMajor, &cc_major);
    query_attr(kCuAttrComputeCapabilityMinor, &cc_minor);

    const int arch_reg_cap = (cc_major == 3 && cc_minor == 0) ? 63 : 255;
    int regs_per_block = 0;
    if (query_attr(kCuAttrMaxRegistersPerBlock, &regs_per_block) && regs_per_block > 0) {
        int warp = std::max(1, hw.gpu.warp_or_simdgroup_width);
        hw.gpu.max_registers_per_thread = std::min(arch_reg_cap, std::max(32, regs_per_block / warp));
    } else {
        hw.gpu.max_registers_per_thread = arch_reg_cap;
    }

    int mem_clock_khz = 0;
    int mem_bus_bits = 0;
    if (query_attr(kCuAttrMemoryClockRateKHz, &mem_clock_khz) && mem_clock_khz > 0 &&
        query_attr(kCuAttrGlobalMemoryBusWidthBits, &mem_bus_bits) && mem_bus_bits > 0) {
        // DDR effective rate = 2 transfers per clock; sustain ~80% of theoretical peak.
        double peak_bw_gbps = 2.0 * static_cast<double>(mem_clock_khz) *
                              (static_cast<double>(mem_bus_bits) / 8.0) * 1.0e-6;
        if (peak_bw_gbps > 20.0) {
            hw.memory_system.sustained_dram_bw_gbps = 0.80 * peak_bw_gbps;
        }
    }

    int sm_clock_khz = 0;
    if (query_attr(kCuAttrClockRateKHz, &sm_clock_khz) && sm_clock_khz > 0 && hw.gpu.compute_units > 0) {
        double cores_per_sm = static_cast<double>(cuda_fp32_cores_per_sm(cc_major, cc_minor));
        double gflops = static_cast<double>(hw.gpu.compute_units) * cores_per_sm * 2.0 *
                        (static_cast<double>(sm_clock_khz) * 1.0e-6);
        if (gflops > 10.0) {
            hw.memory_system.peak_fp32_gflops = gflops;
        }
    }

    if (hw.memory_system.sustained_dram_bw_gbps > 0.0) {
        hw.memory_system.ridge_point_flops_per_byte =
            hw.memory_system.peak_fp32_gflops / hw.memory_system.sustained_dram_bw_gbps;
    }
}

#undef PGAS_CUDAAPI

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
    JsonParser parser(json_text, "HardwareProfile JSON");
    JsonValue root_val = parser.parse_root_object();
    const auto &root = root_val.object_val;

    HardwareProfile hp;
    json_read_string(root, "", "arch_family", &hp.arch_family);

    if (const auto *topo = json_find_object(root, "core_topology")) {
        json_read_int(*topo, "core_topology", "performance_cores", 1, &hp.core_topology.performance_cores);
        json_read_int(*topo, "core_topology", "efficiency_cores", 0, &hp.core_topology.efficiency_cores);
        json_read_int(*topo, "core_topology", "smt_threads_per_core", 1, &hp.core_topology.smt_threads_per_core);
        json_read_string(*topo, "core_topology", "scheduler_policy", &hp.core_topology.scheduler_policy);
    }

    if (const auto *simd = json_find_object(root, "simd")) {
        json_read_int(*simd, "simd", "vector_bits", 8, &hp.simd.vector_bits);
        json_read_bool(*simd, "simd", "fp16_native", &hp.simd.fp16_native);
        json_read_bool(*simd, "simd", "dot_product_i8", &hp.simd.dot_product_i8);
        json_read_int(*simd, "simd", "num_vector_registers", 1, &hp.simd.num_vector_registers);
    }

    if (const auto *cache = json_find_object(root, "cache_hierarchy")) {
        json_read_uint64(*cache, "cache_hierarchy", "l1d_bytes_per_core", 1, &hp.cache_hierarchy.l1d_bytes_per_core);
        json_read_uint64(*cache, "cache_hierarchy", "l2_bytes_per_core", 1, &hp.cache_hierarchy.l2_bytes_per_core);
        json_read_bool(*cache, "cache_hierarchy", "l2_shared_across_cluster", &hp.cache_hierarchy.l2_shared_across_cluster);
        const bool has_cluster_cores = json_read_int(
            *cache, "cache_hierarchy", "cores_per_l2_cluster", 1, &hp.cache_hierarchy.cores_per_l2_cluster);
        if (!has_cluster_cores && hp.cache_hierarchy.l2_shared_across_cluster) {
            hp.cache_hierarchy.cores_per_l2_cluster = std::max(1, hp.core_topology.performance_cores);
        }
        json_read_uint64(*cache, "cache_hierarchy", "slc_or_l3_bytes", 0, &hp.cache_hierarchy.slc_or_l3_bytes);
        json_read_int(*cache, "cache_hierarchy", "cache_line_bytes", 1, &hp.cache_hierarchy.cache_line_bytes);
        json_read_int(*cache, "cache_hierarchy", "tlb_entries", 1, &hp.cache_hierarchy.tlb_entries);
        json_read_int(*cache, "cache_hierarchy", "page_size_bytes", 1, &hp.cache_hierarchy.page_size_bytes);
    }

    bool has_explicit_ridge = false;
    if (const auto *mem = json_find_object(root, "memory_system")) {
        json_read_positive_double(*mem, "memory_system", "sustained_dram_bw_gbps", &hp.memory_system.sustained_dram_bw_gbps);
        json_read_positive_double(*mem, "memory_system", "peak_fp32_gflops", &hp.memory_system.peak_fp32_gflops);
        has_explicit_ridge = json_read_positive_double(
            *mem, "memory_system", "ridge_point_flops_per_byte", &hp.memory_system.ridge_point_flops_per_byte);
    }
    if (!has_explicit_ridge && hp.memory_system.sustained_dram_bw_gbps > 0.0) {
        hp.memory_system.ridge_point_flops_per_byte =
            hp.memory_system.peak_fp32_gflops / hp.memory_system.sustained_dram_bw_gbps;
    }

    if (const auto *gpu = json_find_object(root, "gpu")) {
        json_read_bool(*gpu, "gpu", "present", &hp.gpu.present);
        json_read_int(*gpu, "gpu", "compute_units", 0, &hp.gpu.compute_units);
        json_read_int(*gpu, "gpu", "warp_or_simdgroup_width", 1, &hp.gpu.warp_or_simdgroup_width);
        json_read_int(*gpu, "gpu", "max_threads_per_threadgroup", 1, &hp.gpu.max_threads_per_threadgroup);
        json_read_uint64(*gpu, "gpu", "threadgroup_memory_bytes", 0, &hp.gpu.threadgroup_memory_bytes);
        json_read_int(*gpu, "gpu", "max_registers_per_thread", 1, &hp.gpu.max_registers_per_thread);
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
        if (allow_host_probe && resolved.has_feature(Target::CUDA)) {
            try_probe_cuda_device(hw);
        }
    }

    return hw;
}

std::string HardwareProfile::to_json() const {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << "{\n"
        << "  \"arch_family\": \"" << json_escape(arch_family) << "\",\n"
        << "  \"core_topology\": {\n"
        << "    \"performance_cores\": " << core_topology.performance_cores << ",\n"
        << "    \"efficiency_cores\": " << core_topology.efficiency_cores << ",\n"
        << "    \"smt_threads_per_core\": " << core_topology.smt_threads_per_core << ",\n"
        << "    \"scheduler_policy\": \"" << json_escape(core_topology.scheduler_policy) << "\"\n"
        << "  },\n"
        << "  \"simd\": {\n"
        << "    \"vector_bits\": " << simd.vector_bits << ",\n"
        << "    \"fp16_native\": " << (simd.fp16_native ? "true" : "false") << ",\n"
        << "    \"dot_product_i8\": " << (simd.dot_product_i8 ? "true" : "false") << ",\n"
        << "    \"num_vector_registers\": " << simd.num_vector_registers << "\n"
        << "  },\n"
        << "  \"cache_hierarchy\": {\n"
        << "    \"l1d_bytes_per_core\": " << cache_hierarchy.l1d_bytes_per_core << ",\n"
        << "    \"l2_bytes_per_core\": " << cache_hierarchy.l2_bytes_per_core << ",\n"
        << "    \"l2_shared_across_cluster\": " << (cache_hierarchy.l2_shared_across_cluster ? "true" : "false") << ",\n"
        << "    \"cores_per_l2_cluster\": " << cache_hierarchy.cores_per_l2_cluster << ",\n"
        << "    \"slc_or_l3_bytes\": " << cache_hierarchy.slc_or_l3_bytes << ",\n"
        << "    \"cache_line_bytes\": " << cache_hierarchy.cache_line_bytes << ",\n"
        << "    \"tlb_entries\": " << cache_hierarchy.tlb_entries << ",\n"
        << "    \"page_size_bytes\": " << cache_hierarchy.page_size_bytes << "\n"
        << "  },\n"
        << "  \"memory_system\": {\n"
        << "    \"sustained_dram_bw_gbps\": " << format_json_double(memory_system.sustained_dram_bw_gbps) << ",\n"
        << "    \"peak_fp32_gflops\": " << format_json_double(memory_system.peak_fp32_gflops) << ",\n"
        << "    \"ridge_point_flops_per_byte\": " << format_json_double(memory_system.ridge_point_flops_per_byte) << "\n"
        << "  },\n"
        << "  \"gpu\": {\n"
        << "    \"present\": " << (gpu.present ? "true" : "false") << ",\n"
        << "    \"compute_units\": " << gpu.compute_units << ",\n"
        << "    \"warp_or_simdgroup_width\": " << gpu.warp_or_simdgroup_width << ",\n"
        << "    \"max_threads_per_threadgroup\": " << gpu.max_threads_per_threadgroup << ",\n"
        << "    \"threadgroup_memory_bytes\": " << gpu.threadgroup_memory_bytes << ",\n"
        << "    \"max_registers_per_thread\": " << gpu.max_registers_per_thread << "\n"
        << "  }\n"
        << "}\n";
    return oss.str();
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
