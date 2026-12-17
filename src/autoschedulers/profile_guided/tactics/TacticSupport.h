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
               uint32_t domains_mask = 0,
               DecisionStage stage = DecisionStage::Topology);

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

// Re-synchronizes nested `GPUShared` children attached to `host_node` after a host tile edit.
void resync_gpu_shared_children(ScheduleTree &tree,
                                const FuncNode &host_node,
                                const TacticContext &ctx);

// The 4 stratified hierarchical decision trees registered in `TacticRegistry::default_registry()`:
//   1. `topology_tree_tactic` (`DecisionStage::Topology`): subgraph fusion lattices, sibling
//      `compute_with`, LCA placement, consumer-cone `clone_in`, and multi-octave pyramid topology.
//   2. `residency_tree_tactic` (`DecisionStage::Residency`): memory-tier promotion, `.in()` /
//      `.in().in()` / `cp.async` / RVar-slice / gather staging, and `reorder_storage`.
//   3. `mapping_tree_tactic` (`DecisionStage::Mapping`): single-walk `Pure | Scan | Contraction |
//      Scatter` stage mapping, matrix/streaming compute units, and reduction parallelization.
//   4. `envelope_tree_tactic` (`DecisionStage::Envelope`): `.gpu_max_registers`, `.specialize()`
//      guards, `never_partition_all`, and CPU `.prefetch()`.
extern const TacticDef topology_tree_tactic;
extern const TacticDef residency_tree_tactic;
extern const TacticDef mapping_tree_tactic;
extern const TacticDef envelope_tree_tactic;

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TACTICS_TACTIC_SUPPORT_H
