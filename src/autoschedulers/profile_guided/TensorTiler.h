#ifndef HALIDE_PROFILE_GUIDED_TENSOR_TILER_H
#define HALIDE_PROFILE_GUIDED_TENSOR_TILER_H

#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "RuleHelpers.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"
#include "TuningConfig.h"

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// 4-Tier Rank-Agnostic N-D Tensor & Contraction Tiling Descriptor (Module 3).
// Maps `PureVars x RVars` onto:
//   Tier 0 (Grid):       CPU `.parallel()` / GPU `.gpu_blocks()`
//   Tier 1 (CTA / L2):   Multi-warp CTA `(wx * wy)` or L2 cache tile + outer reduction `ro`
//   Tier 2 (Warp / Vec): SIMD lanes / `.gpu_lanes()` / `MemoryType::Tile` cooperative matrix
//   Tier 3 (Register):   N-D per-thread/per-lane accumulator micro-tile `(u_0..u_k)` + inner `ri`
struct TensorTilePlan {
    bool valid = false;
    int lane_dim = 0;               // Contiguous SIMD / GPULane pure axis
    std::vector<int> spatial_dims;  // Orthogonal pure axes ranked by operand broadcast reuse
    int lane_width = 1;             // SIMD vector width or warp lane count
    int warp_x = 1;                 // Warps/threads along lane_dim (`bx = lane_width * warp_x`)
    int warp_y = 1;                 // Warps/threads along spatial_dims[0]
    int warp_z = 1;                 // Warps/threads along spatial_dims[1] (for >=3D CTAs)
    int reg_lane = 1;               // Register vectors/elements per thread along lane_dim
    int reg_s0 = 1;                 // Register unroll along spatial_dims[0]
    int reg_s1 = 1;                 // Register unroll along spatial_dims[1]
    int rvar_chunk = 16;            // Outer reduction panel step `ro`
    int rvar_inner_unroll = 4;      // Inner FMA pipeline unroll `rii`
    bool use_tensor_core_tile = false;
};

// Solves for the operational-intensity-maximizing 4-tier GPU multi-warp contraction tile plan
// for `node` under `hw` register-file, workgroup-thread, and shared-memory capacity constraints.
// Pure function with no side effects.
TensorTilePlan solve_gpu_nd_contraction_plan(const FuncNode &node,
                                             const StageDimsInfo &dims,
                                             const Target &target,
                                             const HardwareProfile &hw,
                                             const GPUCandidateConfig &gpu_cfg,
                                             const GrammarTuningConfig &gtune);

// Emits Stage 0 (`is_update = false`) or Stage `s >= 1` (`is_update = true`) loop splits, fuses,
// reorderings, and GPUBlock/GPUThread/GPULane/Vectorize/Unroll bindings for a 4-tier multi-warp
// GPU contraction root or block-level `MemoryType::Register` accumulator stage.
// Objective: Launches multi-warp CTAs (`4-8` warps) sharing `GPUShared`/`GPUSharedAsync` panels
// across both channel and spatial dimensions with up to `8x8` register accumulators and 128-bit
// vectorized global epilogue stores.
// Side effects: Populates `st`, `spec.{tile_x, tile_y, tile_extents, unroll_factor}`, and `used_vars`.
bool apply_gpu_multiwarp_tensor_tiling(FuncScheduleSpec &spec,
                                       StageScheduleSpec &st,
                                       const FuncNode &node,
                                       const StageDimsInfo &dims,
                                       bool is_root_stage,
                                       bool is_update_stage,
                                       const std::vector<int64_t> *compute_box_extents,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       const GPUCandidateConfig &gpu_cfg,
                                       const GrammarTuningConfig &gtune,
                                       std::set<std::string> &used_vars);

// Solves and applies rank-agnostic N-D CPU outer-product SIMD register blocking (`ud x ux x uy`,
// e.g., `2 vectors x 3 spatial_x x 2 spatial_y = 12` YMM/ZMM accumulators) for >=3D contractions
// and epilogues where dimension 0 is a contiguous channel axis (`d` in `(d, x, y, b)`).
// Side effects: Populates `st`, `spec.{tile_x, tile_y, tile_extents, unroll_factor}`, and `used_vars`.
bool apply_cpu_nd_channel_first_tiling(FuncScheduleSpec &spec,
                                       StageScheduleSpec &st,
                                       const FuncNode &node,
                                       const StageDimsInfo &dims,
                                       bool is_update_stage,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       const CPUCandidateConfig &cpu_cfg,
                                       const GrammarTuningConfig &gtune,
                                       std::set<std::string> &used_vars,
                                       const std::vector<int64_t> *compute_box_extents = nullptr);

// Attaches paired `GPUShared` / `GPUSharedAsync` `.in()` staging (with `compute_with` barrier
// fusion and optional 128-bit `float4` vector loads) across ALL `RVar`-indexed external/root
// operands feeding a multi-warp contraction stage `cnode`.
// Side effects: Mutates producer `virtual_nodes` (`WrapEdge`) in `tree` and `active_shared_bytes`.
void stage_contraction_operands_in_shared(ScheduleTree &tree,
                                          const DAGInfo &dag,
                                          const FuncNode &cnode,
                                          const FuncNode &root_host_node,
                                          const std::string &shared_anchor_func,
                                          const std::string &shared_anchor_var,
                                          const std::vector<int64_t> &cta_box,
                                          const std::map<std::string, int64_t> *fixed_rvar_step,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          const GPUCandidateConfig &gpu_cfg,
                                          const GrammarTuningConfig &gtune,
                                          uint64_t shared_budget,
                                          uint64_t &active_shared_bytes_inout);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TENSOR_TILER_H
