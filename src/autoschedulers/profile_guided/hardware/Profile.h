#ifndef HALIDE_PROFILE_GUIDED_HARDWARE_PROFILE_H
#define HALIDE_PROFILE_GUIDED_HARDWARE_PROFILE_H

#include "HalidePlugin.h"

#include <cstdint>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct CoreTopology {
    int performance_cores = 4;
    int efficiency_cores = 0;
    int smt_threads_per_core = 1;
    uint64_t thread_stack_bytes = 1048576;
    std::string scheduler_policy = "p_cores_only";
    // True when performance-class cores span distinct speed/cache clusters (e.g. Apple M5
    // "Super" + "Performance" levels), favoring finer parallel task granularity for work-stealing.
    bool heterogeneous_perf_cores = false;

    int effective_threads() const {
        int base_cores = performance_cores > 0 ? performance_cores : 1;
        if (scheduler_policy == "all_cores") {
            base_cores += efficiency_cores;
        }
        int smt = smt_threads_per_core > 0 ? smt_threads_per_core : 1;
        return base_cores * smt;
    }
};

struct SimdInfo {
    int vector_bits = 128;
    bool fp16_native = false;
    bool dot_product_i8 = false;
    int num_vector_registers = 16;

    int natural_lanes(const Type &t) const {
        int elem_bits = t.bits() > 0 ? t.bits() : 32;
        if (elem_bits < 8) {
            elem_bits = 8;
        }
        int lanes = vector_bits / elem_bits;
        return lanes > 0 ? lanes : 1;
    }
};

struct CacheHierarchy {
    uint64_t l1d_bytes_per_core = 32768;
    uint64_t l1d_set_stride_bytes = 4096;
    uint64_t l2_bytes_per_core = 1048576;
    bool l2_shared_across_cluster = false;
    int cores_per_l2_cluster = 1;
    uint64_t slc_or_l3_bytes = 8388608;
    int cache_line_bytes = 64;
    int tlb_entries = 1024;
    int page_size_bytes = 4096;
};

struct MemorySystem {
    double sustained_dram_bw_gbps = 32.0;
    double peak_fp32_gflops = 512.0;
    double ridge_point_flops_per_byte = 16.0;
    // Per-call cost of a fresh heap allocation per byte beyond writing it (first-touch page
    // faults), measured on CPU hosts and quantized to quarter-octave steps; 0 when unknown.
    double alloc_ns_per_byte = 0.0;
    // Sustained ops/ns of vectorized, parallel stencil code on cache-resident data, measured on
    // CPU/GPU hosts and quantized to quarter-octave steps; 0 when unknown (use `peak_fp32_gflops`).
    double sustained_gops = 0.0;
    // Per-kernel dispatch overhead (ns) measured on host-capable GPU targets and quantized to
    // quarter-octave steps; 0 when unknown (use `PrunerConfig::gpu_kernel_launch_ns`).
    double gpu_launch_ns = 0.0;
    // STREAM-scale DRAM bandwidth (GB/s) measured on host-JIT targets and quantized to
    // quarter-octave steps; 0 when unknown (use `sustained_dram_bw_gbps`).
    double measured_dram_bw_gbps = 0.0;
};

struct GPUInfo {
    bool present = false;
    int compute_units = 0;
    int warp_or_simdgroup_width = 32;
    int max_threads_per_threadgroup = 1024;
    int max_threadgroup_dim_z = 64;
    int max_threads_per_sm = 1536;
    int max_blocks_per_sm = 16;
    int registers_per_sm = 65536;
    uint64_t threadgroup_memory_bytes = 49152;
    int max_registers_per_thread = 255;
    int max_vector_load_bytes = 16;
    int max_vector_lanes = 16;
    int shared_memory_banks = 32;
    int shared_bank_width_bytes = 4;
    bool unified_memory = false;
    bool dynamic_caching = false;
    bool supports_fp64 = false;
    bool supports_int64 = false;
};

struct HardwareProfile {
    std::string arch_family = "x86_64";
    CoreTopology core_topology;
    SimdInfo simd;
    CacheHierarchy cache_hierarchy;
    MemorySystem memory_system;
    GPUInfo gpu;

    static HardwareProfile load_from_json_file(const std::string &path);
    static HardwareProfile parse_json(const std::string &json_text);
    static HardwareProfile probe_for_target(const Target &target, bool allow_host_probe = true);

    std::string to_json() const;
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_HARDWARE_PROFILE_H
