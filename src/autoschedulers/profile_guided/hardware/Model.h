#ifndef HALIDE_PROFILE_GUIDED_HARDWARE_MODEL_H
#define HALIDE_PROFILE_GUIDED_HARDWARE_MODEL_H

// Declarative hardware capabilities, N-tier memory hierarchy, and calibrated cost model (Layer 2).

#include "Config.h"
#include "analysis/Algebra.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct FuncNode;
struct StageAnalysis;

enum class ExecutionScope : uint8_t {
    Thread = 0,
    ThreadSIMD = 1,
    WarpCooperative = 2,
    ClusterStreaming = 3,
    BlockOrCore = 4,
    Cluster = 5,
    Device = 6,
};

enum class MemoryTierId : uint8_t {
    Register = 0,
    TileRegister = 1,
    CPUStack = 2,
    L1D = 3,
    GPUShared = 4,
    GPUSharedAsync = 5,
    L2 = 6,
    SLCOrLLC = 7,
    DRAM = 8,
    ThreadFastHeap = 9,
};

enum class ComputeUnitKind : uint8_t {
    Scalar = 0,
    NativeSIMD = 1,
    NarrowDotProduct = 2,
    StreamingSIMD = 3,
    MatrixTile = 4,  // `MemoryType::Tile` cooperative matrix / AMX tile
};

struct ComputeUnitSpec {
    std::string id;
    ComputeUnitKind kind = ComputeUnitKind::Scalar;
    ExecutionScope scope = ExecutionScope::Thread;
    bool requires_bilinear_mma = false;
    std::vector<Type> supported_lhs_types;
    std::vector<Type> supported_acc_types;
    int tile_m = 1;
    int tile_n = 1;
    int tile_k = 1;
    int vector_bits = 32;
    int register_count = 16;
    double throughput_ops_per_ns = 1.0;
    int min_stage_alu_ops = 0;
    bool compatible_with_profiler = true;
    bool enabled_in_halide_codegen = true;
    MemoryTierId accumulator_tier = MemoryTierId::Register;
    MemoryTierId preferred_staging_tier = MemoryTierId::L1D;
    bool supports_nd_spatial_contraction = false;
    double transition_overhead_ns = 0.0;

    bool supports_contraction(const ContractionTrait &ct) const;
};

enum class TransferKind : uint8_t {
    CooperativeVector = 0,
    AsyncGlobalToShared = 1,
    BulkTensorDMA = 2,
};

struct TransferEngineSpec {
    std::string id;
    MemoryType memory_type = MemoryType::GPUSharedAsync;
    std::vector<int> transaction_bytes = {4, 8, 16};
    bool requires_unpredicated_bounds = true;
    bool requires_constant_dim0_modulus = true;
    TransferKind kind = TransferKind::AsyncGlobalToShared;
    MemoryTierId src_tier = MemoryTierId::DRAM;
    MemoryTierId dst_tier = MemoryTierId::GPUSharedAsync;

    bool can_transfer_vector(int elem_bytes,
                             int vec_lanes,
                             int64_t ext0,
                             int bx,
                             bool anchor_dim0_const) const;
    bool can_transfer_scalar(int elem_bytes) const;
};

using AsyncCopySpec = TransferEngineSpec;

struct HardwareCapabilities {
    bool is_gpu = false;
    std::vector<ComputeUnitSpec> compute_units;
    std::vector<AsyncCopySpec> async_copy_units;
    std::vector<TransferEngineSpec> transfer_engines;
    std::vector<Type> supported_atomic_types;
    bool supports_gpu_lanes = false;
    bool supports_cpu_threads = true;
    bool supports_fp64 = true;
    bool supports_int64 = true;
    bool supports_cuda_max_registers = false;
    bool supports_gpu_tensor_cores = false;
    bool prefers_capacity_driven_gpu_fusion = false;
    bool portable_gpu_workgroup_cap = false;
    bool sanitizer_active = false;
    int max_shader_vector_lanes = 16;
    int max_gpu_workgroup_threads = 1024;
    int warp_width = 32;

    // Capabilities determined by `target` alone: `is_gpu`, `supports_cpu_threads`,
    // `supports_fp64`, `supports_int64`, `supports_cuda_max_registers`,
    // `supports_gpu_tensor_cores`, `portable_gpu_workgroup_cap`, `sanitizer_active`,
    // `max_shader_vector_lanes`, and `supported_atomic_types`. The remaining fields keep their
    // defaults; use `HardwareModel::from_profile` when they are needed.
    static HardwareCapabilities from_target(const Target &target);

    // Async global->shared copy engines available on `target` (CUDA `cp.async` on sm_80+), or
    // none when `enable_gpu_shared_async` is off.
    static std::vector<AsyncCopySpec> async_copy_units_for(const Target &target, bool enable_gpu_shared_async);

    // Cooperative and asynchronous memory-tier transfer engines available on `(target, hw)`.
    static std::vector<TransferEngineSpec> transfer_engines_for(const Target &target,
                                                                const HardwareProfile &hw,
                                                                bool enable_gpu_shared_async);

    // Whether `target` can lower `ForType::GPULane` (`LowerWarpShuffles`), which needs
    // fixed-width lockstep warp/SIMD-group shuffles: CUDA, or Metal on ARM (Apple 32-wide
    // SIMD-groups), with a known width of at least 4. Shader backends (D3D12Compute, Vulkan,
    // OpenCL, WebGPU) reject `GPULane` and use `GPUThread` + `Vectorize` instead.
    static bool gpu_lanes_supported(const Target &target, const HardwareProfile &hw);

    bool supports_device_type(Type t) const;
    bool supports_atomic(Type t) const;
    const ComputeUnitSpec *find_unit(const std::string &id) const;
    const TransferEngineSpec *find_transfer_engine(MemoryTierId src,
                                                   MemoryTierId dst,
                                                   TransferKind kind) const;
    std::vector<const ComputeUnitSpec *> matching_units_for_stage(
        const StageAlgebra &alg,
        Type stage_out_type,
        bool require_codegen_enabled = true) const;
};

struct MemoryTierSpec {
    MemoryTierId tier = MemoryTierId::DRAM;
    std::string name;
    MemoryType halide_mem_type = MemoryType::Auto;
    ExecutionScope scope = ExecutionScope::Device;
    uint64_t capacity_bytes = 0;
    double utilization_cap = 1.0;
    int line_or_bank_bytes = 64;
    int num_banks_or_sets = 1;
    bool liveness_interval_packed = false;
    bool requires_constant_extents = false;

    uint64_t effective_budget_bytes() const {
        if (capacity_bytes == 0) {
            return 0;
        }
        return static_cast<uint64_t>(utilization_cap * static_cast<double>(capacity_bytes));
    }
};

struct MemoryHierarchy {
    std::vector<MemoryTierSpec> tiers;

    const MemoryTierSpec *find_tier(MemoryTierId id) const;
    uint64_t effective_budget(MemoryTierId id, uint64_t fallback = 0) const;
};

// Declarative execution topology mapping abstract Grid -> Workgroup -> Subgroup -> Lane levels
// onto Halide loop annotations, memory tiers, register budgets, and unit occupancy limits.
struct ExecutionHierarchy {
    LoopAnnotation grid_annotation = LoopAnnotation::Parallel;
    LoopAnnotation subgroup_annotation = LoopAnnotation::Vectorize;
    LoopAnnotation lane_annotation = LoopAnnotation::Vectorize;
    MemoryTierId fast_tile_tier = MemoryTierId::CPUStack;
    MemoryTierId shared_tile_tier = MemoryTierId::L2;
    MemoryTierId outer_cache_tier = MemoryTierId::SLCOrLLC;
    int parallel_units = 1;
    int subgroup_width = 1;
    int max_grid_dims = 8;
    int max_workgroup_threads = 1;
    int max_workgroup_dim_z = 65536;
    int registers_per_lane = 16;
    int registers_per_unit = 0;
    int max_workgroups_per_unit = 1;
    int max_lanes_per_unit = 1;
    int max_coalesced_load_bytes = 16;
    bool supports_sliding_ring_folding = true;
    bool supports_hoist_storage_across_grid = true;
    bool requires_workgroup_barrier = false;
    bool heterogeneous_grid_units = false;

    int natural_lanes_for_bytes(int elem_bytes) const {
        const int eb = (std::max)(1, elem_bytes);
        return (std::max)(1, max_coalesced_load_bytes / eb);
    }

    bool has_simt_workgroups() const {
        return grid_annotation == LoopAnnotation::GPUBlock;
    }

    bool has_shared_scratchpad() const {
        return fast_tile_tier == MemoryTierId::GPUShared;
    }

    bool supports_subgroup_lanes() const {
        return (subgroup_annotation == LoopAnnotation::GPULane ||
                lane_annotation == LoopAnnotation::GPULane) &&
               subgroup_width >= 4;
    }

    bool supports_task_rings() const {
        return supports_sliding_ring_folding && !requires_workgroup_barrier;
    }

    MemoryType fast_tile_memory_type() const {
        return has_shared_scratchpad() ? MemoryType::GPUShared : MemoryType::Stack;
    }

    int estimate_active_workgroups_per_unit(int workgroup_threads,
                                            uint64_t shared_bytes,
                                            int regs_per_thread,
                                            uint64_t unit_shared_capacity) const;
};

// Separates physical/probed machine rates from compiler/structural heuristic priors so true
// measured DRAM bandwidth can be recorded without distorting AST/compile complexity cutoffs.
struct CostModelParams {
    // Physical / startup-probed rates:
    double dram_bw_bytes_per_ns = 32.0;
    double slc_bw_bytes_per_ns = 80.0;
    double l2_bw_bytes_per_ns = 256.0;
    double l1_bw_bytes_per_ns = 512.0;
    double sustained_alu_ops_per_ns = 200.0;
    double peak_compute_ops_per_ns = 200.0;
    double structural_dram_bw_bytes_per_ns = 32.0;
    double ridge_point_ops_per_byte = 10.0;
    double alloc_ns_per_byte = 0.0;
    double launch_or_barrier_ns = 25000.0;
    double per_task_dispatch_ns = 150.0;

    // Explicit compiler & structural priors:
    double ast_inline_compile_penalty_ns_per_op = 25.0;
    double gather_cache_miss_multiplier = 4.0;
    double strided_simd_penalty = 1.25;
    double histogram_simd_penalty = 2.0;

    double tier_bandwidth_bytes_per_ns(MemoryTierId tier) const {
        switch (tier) {
        case MemoryTierId::Register:
        case MemoryTierId::TileRegister:
            return peak_compute_ops_per_ns * 16.0;
        case MemoryTierId::CPUStack:
        case MemoryTierId::L1D:
        case MemoryTierId::GPUShared:
        case MemoryTierId::GPUSharedAsync:
        case MemoryTierId::ThreadFastHeap:
            return l1_bw_bytes_per_ns;
        case MemoryTierId::L2:
            return l2_bw_bytes_per_ns;
        case MemoryTierId::SLCOrLLC:
            return slc_bw_bytes_per_ns;
        case MemoryTierId::DRAM:
            return dram_bw_bytes_per_ns;
        }
        return dram_bw_bytes_per_ns;
    }

    double serial_time_ns(int64_t ops, int64_t bytes) const {
        const double compute_ns =
            static_cast<double>((std::max)(int64_t{0}, ops)) /
            (std::max)(1e-6, sustained_alu_ops_per_ns);
        const double mem_ns =
            static_cast<double>((std::max)(int64_t{0}, bytes)) /
            (std::max)(1e-6, dram_bw_bytes_per_ns);
        return (std::max)(compute_ns, mem_ns);
    }

    bool parallel_payoff_positive(int workers, int64_t ops, int64_t bytes) const {
        if (workers <= 1) {
            return false;
        }
        const double w = static_cast<double>(workers);
        return serial_time_ns(ops, bytes) * (1.0 - 1.0 / w) >
               (launch_or_barrier_ns + w * per_task_dispatch_ns);
    }
};

struct HardwareModel {
    HardwareProfile raw_profile;
    HardwareCapabilities caps;
    ExecutionHierarchy hierarchy;
    MemoryHierarchy memory;
    CostModelParams costs;

    static HardwareModel from_profile(const Target &target,
                                      const HardwareProfile &hw,
                                      const TuningConfig &tuning = TuningConfig{});
};

// Returns true when `tree` activates any compute unit or target directive incompatible with
// Halide's sampling `Target::Profile` runtime (e.g., ARM `SME2` `.sme_streaming()` closures).
bool schedule_uses_profiler_incompatible_feature(const ScheduleTree &tree,
                                                 const HardwareCapabilities &caps);

// Live-SSA vector register unroll bound: max(1, floor(reg_cap * num_vec_regs / live_ssa)).
int max_live_ssa_unroll(const FuncNode &node,
                        int stage_index,
                        const HardwareModel &hw_model,
                        double reg_utilization_cap = 0.75);

// Physical register-budget narrow-SIMD widening multiplier for CPU stages: widens narrow
// intermediate types (`min_ast_elem_bytes < elem_bytes`) up to `max_vector_multiple` while
// keeping promoted live SSA values within `max_acc_regs` on heavily unrolled RVar updates.
int compute_cpu_narrow_simd_mult(const FuncNode &node,
                                 const StageAnalysis *sa,
                                 int max_acc_regs,
                                 const GrammarConfig &gtune);

// Device-agnostic coalesced vector-load lanes across CPU SIMD and GPU threadgroups.
int compute_coalesced_vector_load_lanes(const FuncNode &node,
                                        const HardwareModel &hw_model,
                                        int64_t dim0_extent,
                                        int threads_x = 1);

// Hardware-parametric coalesced GPU vector-load lanes.
int compute_gpu_vector_load_lanes(const FuncNode &node,
                                  const Target &target,
                                  const HardwareProfile &hw,
                                  int64_t dim0_extent,
                                  int threads_x);

// Number-theoretic coprime stride padding modulus (Invariant 7) avoiding GPU shared-memory
// bank conflicts and CPU L1D power-of-two cache-set aliasing.
int compute_coprime_stride_modulus(const FuncNode &node,
                                   const std::vector<int64_t> &box_extents,
                                   MemoryTierId tier_id,
                                   int base_align_elems,
                                   const HardwareModel &hw_model,
                                   const GrammarConfig &gtune);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_HARDWARE_MODEL_H
