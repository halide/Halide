#ifndef HALIDE_PROFILE_GUIDED_TACTICS_TACTIC_SUPPORT_H
#define HALIDE_PROFILE_GUIDED_TACTICS_TACTIC_SUPPORT_H

// Internal helpers and tactic factory functions shared across `tactics/*.cpp`.

#include "analysis/Dataflow.h"
#include "estimates/Estimates.h"
#include "synthesis/Rewrites.h"
#include "synthesis/StorageGPU.h"
#include "synthesis/Synthesis.h"
#include "synthesis/Tiling.h"
#include "tactics/Tactics.h"

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Appends a move to `out`. When `rationale` is set, also records a `TacticAttribution` in `cand`
// on each of `mutated_funcs` (or on `target_func` when there are none).
void emit_move(std::vector<ScheduleMove> &out,
               std::string tactic_name,
               const std::string &target_func,
               ScheduleTree cand,
               int subgraph_id,
               std::set<std::string> mutated_funcs,
               double delta_ns,
               std::string rationale = {},
               uint32_t domains_mask = 0);

// Whether `spec` has a staging node of `kind`.
inline bool has_staging(const FuncScheduleSpec &spec, StagingKind kind) {
    return std::any_of(spec.stagings.begin(), spec.stagings.end(),
                       [&](const StagingSpec &vn) { return vn.kind == kind; });
}

// Resets `spec` to `ComputeRoot` with no anchors, storage folding, or hoisting.
inline void clear_placement_anchors(FuncScheduleSpec &spec) {
    spec.placement = PlacementKind::ComputeRoot;
    spec.clear_anchors();
    spec.fold_storage.reset();
    spec.hoist_storage = false;
}

template<typename Pred>
bool any_stage(const FuncNode &node, Pred pred) {
    return std::any_of(node.stages.begin(), node.stages.end(), pred);
}

// Convenience wrappers delegating to `estimates/Estimates::tier_budget_bytes`.
inline uint64_t tier_budget_bytes(const TacticContext &ctx, MemoryTierId tier) {
    return tier_budget_bytes(ctx.hw_model, ctx.tuning, tier);
}
inline uint64_t tier_budget_bytes(const ExplainContext &ctx, MemoryTierId tier) {
    return tier_budget_bytes(ctx.hw_model, ctx.tuning, tier);
}

// Structural & group-anchor helpers (used by GroupMerge, GatherSplitCone, SlicePyramidHoist, ...).
std::vector<int> root_host_indices(const FuncGraphInfo &dag, const ScheduleTree &tree);

bool find_root_host_anchors(const FuncNode &host_node,
                            const TraceReport *trace,
                            const ScheduleTree &tree,
                            bool is_gpu,
                            std::string *outer_anchor,
                            std::string *inner_anchor);

// Thin `TacticContext` forwarding wrappers onto `synthesis/Tiling` and `synthesis/StorageGPU`.
inline void retile_attached(FuncScheduleSpec &spec,
                            const FuncNode &node,
                            const TacticContext &ctx,
                            FusionDepth level,
                            const std::vector<int64_t> *compute_box = nullptr) {
    retile_attached_func(spec, node, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                         ctx.tuning.grammar, level, compute_box);
}

inline void retile_attached_gpu_shared(FuncScheduleSpec &spec,
                                       const FuncNode &node,
                                       const TacticContext &ctx,
                                       const std::vector<int64_t> &compute_box,
                                       const FuncScheduleSpec *host_spec = nullptr) {
    retile_attached_gpu_shared_func(spec, node, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                    ctx.tuning.tactics, ctx.tuning.grammar, compute_box, host_spec);
}

inline StagingSpec build_edge_staging_spec(const TacticContext &ctx,
                                           const FuncNode &pnode,
                                           PlacementKind prod_placement,
                                           const FuncNode &anchor_node,
                                           const FuncScheduleSpec &anchor_spec,
                                           std::vector<std::string> consumer_funcs,
                                           const std::string &at_var,
                                           const std::vector<int64_t> &pbox,
                                           uint64_t est_bytes,
                                           MemoryType mem_type,
                                           bool adapt_gpu_threads = true,
                                           int override_gpu_bx = 0,
                                           int override_gpu_by = 0) {
    return synthesize_edge_staging_spec(ctx.hw_model, ctx.target, ctx.tuning, pnode, prod_placement,
                                        anchor_node, anchor_spec, std::move(consumer_funcs), at_var,
                                        pbox, est_bytes, mem_type, adapt_gpu_threads,
                                        override_gpu_bx, override_gpu_by);
}

std::string sparse_gather_diagnostic(const ExplainContext &ctx, int func_idx);

// CEGAR bottleneck helpers.
std::vector<int> resolve_cegar_bottlenecks(const TacticContext &ctx);
FuncProfileMetrics lookup_func_metrics(const TacticContext &ctx, const std::string &name);

int natural_output_lanes(const FuncNode &node, const HardwareModel &hw_model);

// The 10 orthogonal scheduling tactics registered in `TacticRegistry::default_registry()`,
// each defined in its own thin `tactics/<Name>.cpp` wrapper delegating `make_proposals` to
// `proposals/<Domain>Proposals.{h,cpp}`:
//
//   - `fuse_subgraph_tactic` (`FuseSubgraph`):
//       What: Whole-subgraph vertical producer-consumer fusion & horizontal sibling `compute_with`.
//       How:  Reverse-topo lattice sweeps (GPUShared/Register, CPU SlidingRing/OuterTile/SharedCut),
//             chunked 2D stencil chains, cascaded L1/Stack chains, and sibling co-staging.
//       Results: Multi-Func fused subgraph proposals reducing DRAM round-trips and kernel launches.
//   - `parallelize_reduction_tactic` (`ParallelizeReduction`):
//       What: Exposes parallelism in reductions and scatter updates.
//       How:  `SelfWrapRoot` scatter privatization, associative `.rfactor()`, hardware `.atomic()`,
//             and GPU warp-lane scatter atomics.
//       Results: Parallelized update/scatter proposals scaling to CPU threads or GPU warps/blocks.
//   - `place_func_tactic` (`PlaceFunc`):
//       What: Navigates the 1D placement lattice (`Inline <-> ComputeAt <-> StoreAt <-> Root`).
//       How:  Seed `GroupMerge` & `RecomputeOrStore`; CEGAR `BottleneckInline`, `OutwardHoist`,
//             `InwardFusion`, `LcaLadderStep`, and `RootParallelFuse`.
//       Results: Placement proposals balancing recomputation against intermediate buffer traffic.
//   - `reorder_storage_tactic` (`ReorderStorage`):
//       What: Aligns buffer memory layouts and innermost loops to eliminate gather/scatter strides.
//       How:  Transposes storage (`reorder_storage`) and swaps/re-vectorizes the two inner loops
//             on gather/scatter bottlenecks or consumer `preferred_reuse_lane_dim` boundaries.
//       Results: Storage-layout and inner-loop swap proposals improving SIMD/memory coalescing.
//   - `schedule_pyramid_tactic` (`SchedulePyramid`):
//       What: Coordinates multi-octave image pyramids (`max_pyramid_depth >= 2`).
//       How:  Resolution-adaptive GPU octave blocks, CPU 4D slice-parallel `(z, c)` hoisting into
//             LLC-resident cones, and 3D CPU `(x, c, y)` octave layout + `never_partition_all`.
//       Results: Coordinated pyramid proposals eliminating cross-octave DRAM spills & compile blowup.
//   - `split_consumers_tactic` (`SplitConsumers`):
//       What: Splits multi-consumer producer cones via `.clone_in()`.
//       How:  Separates sparse-gather, stencil, and disjoint scatter consumer paths within per-host
//             capacity budgets, and dissolves CEGAR multi-consumer soft cuts when recompute < DRAM.
//       Results: `SplitCone` + inline proposals avoiding full-volume producer materialization.
//   - `stage_operand_tactic` (`StageOperand`):
//       What: Stages reused operands into on-chip memory tiers (`Stack`, `GPUShared`, `Register`).
//       How:  Tier promotion, `.in()` edge/chain/RVar-slice/external-gather wrappers, `cp.async`
//             (`GPUSharedAsync`) upgrades, and GPU shared->register double-staging (`.in().in()`).
//       Results: Operand-staging proposals hiding global latency and increasing on-chip reuse.
//   - `tile_reduction_tactic` (`TileReduction`):
//       What: Maps contractions to hardware units and register accumulator micro-tiles.
//       How:  ARM SME2 streaming, `MemoryType::Tile` MMA (`WMMA`/`simdgroup_matrix`/`AMX`+VNNI),
//             register-capacity accumulator blocking, RVar chunking, and GPU block-register staging.
//       Results: High-arithmetic-intensity contraction proposals saturating FMA/matrix units.
//   - `tune_execution_tactic` (`TuneExecution`):
//       What: Applies low-level codegen and runtime execution hints.
//       How:  CUDA `.cuda_max_registers` caps, `.specialize()` fast-path guards, `never_partition_all`,
//             and CPU `.prefetch()` for L1-exceeding root producers.
//       Results: Execution-hint proposals raising occupancy, cutting code size, and hiding latency.
//   - `tune_loops_tactic` (`TuneLoops`):
//       What: Tunes loop tiling, coarsening, folding, vector width, and boundary tail strategies.
//       How:  Seed `SlidingRingFold`, `CacheBlockTiling`, `GpuThreadCoarsening`, `TransposeScanTiling`,
//             and `InvertBroadcast`; CEGAR `UtilizationAndTail`, `VectorAndLocality`, `TileAndUnroll`.
//       Results: Loop-nest proposals optimizing cache footprints, thread utilization, and ILP.
extern const TacticDef fuse_subgraph_tactic;
extern const TacticDef parallelize_reduction_tactic;
extern const TacticDef place_func_tactic;
extern const TacticDef reorder_storage_tactic;
extern const TacticDef schedule_pyramid_tactic;
extern const TacticDef split_consumers_tactic;
extern const TacticDef stage_operand_tactic;
extern const TacticDef tile_reduction_tactic;
extern const TacticDef tune_execution_tactic;
extern const TacticDef tune_loops_tactic;

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TACTICS_TACTIC_SUPPORT_H
