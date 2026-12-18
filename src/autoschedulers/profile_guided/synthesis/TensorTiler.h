#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_TENSOR_TILER_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_TENSOR_TILER_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/Dataflow.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"
#include "synthesis/Synthesis.h"

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct CpuMicroTileShape {
    int uc = 1;  // Contiguous SIMD-vector channel unroll
    int ux = 1;  // Primary spatial unroll
    int uy = 1;  // Secondary spatial unroll
};

struct GpuRegisterTileShape {
    int cx = 2;  // Per-thread X coarsening
    int cy = 2;  // Per-thread Y coarsening
};

// Closed-form register-file solver for CPU outer-product micro-tiles `(uc, ux, uy)`: ranks
// candidates maximizing register arithmetic intensity `(uc * ux * uy) / (uc + ux * uy)` subject
// to `uc * ux * uy + uc + 2 <= register_count` and `uc * ux * uy <= cap * register_count`.
std::vector<CpuMicroTileShape> synthesize_cpu_register_micro_tiles(const HardwareModel &hw_model,
                                                                   const GrammarConfig &gtune,
                                                                   int max_results = 7,
                                                                   int64_t ext_x = 0,
                                                                   int64_t ext_y = 0,
                                                                   int64_t ext_c = 0,
                                                                   int vec_lanes = 0);

// Closed-form register-file solver for GPU per-thread coarsening tiles `(cx, cy)`: ranks
// power-of-two tiles maximizing `(cx * cy) / (cx + cy)` within `max_dim` and `max_accumulators`.
std::vector<GpuRegisterTileShape> synthesize_gpu_register_tiles(int max_dim,
                                                                int max_accumulators,
                                                                int max_results = 6);

// 4-Tier Rank-Agnostic N-D Tensor & Contraction Tiling Descriptor.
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
    int warp_y = 1;                 // Warps/threads along spatial_dims[0]
    int warp_z = 1;                 // Warps/threads along spatial_dims[1] (for >=3D CTAs)
    int reg_s0 = 1;                 // Register unroll along spatial_dims[0]
    int reg_s1 = 1;                 // Register unroll along spatial_dims[1]
    int rvar_chunk = 16;            // Outer reduction panel step `ro`
};

// Solves for the operational-intensity-maximizing 4-tier GPU multi-warp contraction tile plan
// for `node` under `hw_model` register-file, workgroup-thread, and shared-memory capacity constraints.
// Pure function with no side effects.
TensorTilePlan solve_gpu_nd_contraction_plan(const FuncNode &node,
                                             const StageDimsInfo &dims,
                                             const HardwareModel &hw_model,
                                             const ScopeTilePlan &plan,
                                             const GrammarConfig &gtune);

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
                                       const HardwareModel &hw_model,
                                       const ScopeTilePlan &plan,
                                       const GrammarConfig &gtune,
                                       std::set<std::string> &used_vars);

// Synthesizes Stage 0 (init) and Stage 1 (update) of a 3D+ channel-innermost GPU contraction
// (`(d, x, y, ...)` with `d` in `[8, 128]`), binding `dt` innermost on `GPUThread` for coalesced
// channel loads/stores, tiling `(x, y)` into `(tx, ty)` `GPUThread`s times `2 x 2 = 4` unrolled
// register accumulators within `min(256, max_workgroup_threads)`, and keeping `RVar`s inside
// `GPUBlock` (`ro` outside `GPUThread` when `has_nonwrapper_rvar_producer`).
bool synthesize_gpu_channel_inner_reg_tile(FuncScheduleSpec &spec,
                                           const FuncNode &node,
                                           const TraceReport *trace,
                                           const HardwareModel &hw_model,
                                           const GrammarConfig &gtune);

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
                                       const HardwareModel &hw_model,
                                       const ScopeTilePlan &plan,
                                       const GrammarConfig &gtune,
                                       std::set<std::string> &used_vars,
                                       const std::vector<int64_t> *compute_box_extents = nullptr);

// Synthesizes stage 0/1 vectorized MMA accumulator schedules (`MemoryType::Tile`) for `(tile_n, tile_m, tile_k)`.
std::pair<StageScheduleSpec, StageScheduleSpec> synthesize_mma_stages(
    const std::string &px,
    const std::string &py,
    const std::string &rk,
    int tile_n,
    int tile_m,
    int tile_k,
    const std::vector<std::string> &extra_pure_dims = {},
    const std::vector<std::string> &extra_rvars = {},
    bool unroll_subtiles = false,
    int tiles_n = 2,
    int tiles_m = 2);

// Attaches `prod_node` as a `MemoryType::Tile` MMA accumulator inside `epilogue.anchor_var`.
bool attach_mma_accumulator(ScheduleTree &cand,
                            const FuncGraphInfo &dag,
                            const FuncNode &prod_node,
                            const StageAnalysis &upd_sa,
                            const FuncNode &epilogue,
                            const std::string &anchor_var,
                            const ComputeUnitSpec &unit,
                            int tile_k,
                            int tiles_n = 1,
                            int tiles_m = 1);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_TENSOR_TILER_H
