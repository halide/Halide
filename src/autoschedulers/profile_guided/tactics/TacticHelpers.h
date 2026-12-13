#ifndef HALIDE_PROFILE_GUIDED_TACTICS_TACTIC_HELPERS_H
#define HALIDE_PROFILE_GUIDED_TACTICS_TACTIC_HELPERS_H

// Internal helpers and tactic factory functions shared across `tactics/*.cpp`.

#include "synthesis/CandidateConfig.h"
#include "tactics/Tactics.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

template<typename Pred>
bool any_stage(const FuncNode &node, Pred pred) {
    return std::any_of(node.stages.begin(), node.stages.end(), pred);
}

// True when `node` is a single-stage, zero-ALU, single-load identity or constant-slice alias of
// one producer that is guaranteed to stay materialized (either multi-stage / structural-cut /
// non-inlinable, or a multi-consumer GPU hub when `allow_gpu_shared_hub_producer` is true).
bool is_zero_alu_alias(const FuncGraphInfo &dag,
                       const FuncNode &node,
                       bool allow_gpu_shared_hub_producer = false);

// Returns the effective byte budget for `tier` from `ctx.hw_model.memory`, falling back to
// `ctx.tuning.tactics.fallback_*_budget_bytes` when the hardware model omits that tier.
uint64_t tier_budget_bytes(const TacticalContext &ctx, MemoryTierId tier);
uint64_t tier_budget_bytes(const ExplainContext &ctx, MemoryTierId tier);

// Structural & group-anchor helpers (used by GroupMerge, GatherSplitCone, SlicePyramidHoist, ...).
std::vector<int> resolve_group_sinks(const FuncGraphInfo &dag, const ScheduleTree &tree);

bool find_root_host_anchors(const FuncNode &host_node,
                            const TraceReport *trace,
                            const ScheduleTree &tree,
                            bool is_gpu,
                            std::string *outer_anchor,
                            std::string *inner_anchor);

void retile_attached(FuncScheduleSpec &spec,
                     const FuncNode &node,
                     const TacticalContext &ctx,
                     DominanceLatticeLevel level,
                     const std::vector<int64_t> *compute_box = nullptr);

void retile_attached_gpu_shared(FuncScheduleSpec &spec,
                                const FuncNode &node,
                                const TacticalContext &ctx,
                                const std::vector<int64_t> &compute_box,
                                const FuncScheduleSpec *host_spec = nullptr);

// Re-tiles `GPUShared` `ComputeAt` children anchored to a mutated GPU `ComputeRoot` host so
// their cooperative `(bx, by)` thread counts stay matched to the host's updated block shape.
void resync_gpu_shared_children(ScheduleTree &tree,
                                const FuncNode &host_node,
                                const TacticalContext &ctx);

// Builds a `StagingKind::WrapEdge` staging spec for `pnode` anchored at `anchor_node.at_var`,
// configuring GPU cooperative load thread shapes, bank-conflict coprime alignment, and `cp.async`
// upgrades when `adapt_gpu_threads` is true. Optional `override_gpu_bx`/`override_gpu_by` let
// halo-shrunk consumers keep warp-aligned cooperative loader threads.
StagingSpec build_edge_staging_spec(const TacticalContext &ctx,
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
                                    int override_gpu_by = 0);

double effective_root_buffer_bytes(const FuncNode &node, const FuncScheduleSpec &spec);

std::string sparse_gather_diagnostic(const ExplainContext &ctx, int func_idx);

// CEGAR bottleneck & loop-manipulation helpers.
std::vector<int> resolve_cegar_bottlenecks(const TacticalContext &ctx);
FuncProfileMetrics lookup_func_metrics(const TacticalContext &ctx, const std::string &name);

void clear_compute_with_links(ScheduleTree &tree, const std::string &func_name);

bool is_var_referenced_externally(const ScheduleTree &tree,
                                  const std::string &func_name,
                                  const std::string &var_name);

bool has_upstream_attached_producers(const ScheduleTree &tree, const std::string &func_name);

LoopAnnotation get_loop_annotation(const StageScheduleSpec &st, const std::string &var);

void set_loop_annotation(StageScheduleSpec &st,
                         const std::string &var,
                         LoopAnnotation ann,
                         bool is_rvar = false);

bool is_fused_source_var(const StageScheduleSpec &st, const std::string &var);
int min_downstream_split_factor(const StageScheduleSpec &st, const std::string &split_inner_var);

void classify_stage_loop_rvar(const FuncNode &node,
                              int stage_index,
                              const std::string &loop_var,
                              bool &is_rvar_out,
                              bool &is_sequential_rvar_out);

double estimate_func_alu_per_byte(const FuncNode &node, const FuncProfileMetrics &metrics);

int cegar_lanes(const FuncNode &node, const HardwareModel &hw_model);

void split_loop_in_place(StageScheduleSpec &st,
                         const std::string &var,
                         const std::string &outer,
                         const std::string &inner,
                         int factor,
                         TailStrategy tail,
                         bool is_rvar);

inline void emit_local_move(std::vector<ScheduleMove> &out,
                            std::string tactic_name,
                            const std::string &target_func,
                            ScheduleTree cand,
                            int subgraph_id,
                            std::set<std::string> mutated_funcs,
                            double priority,
                            std::string rationale,
                            uint32_t domains_mask) {
    emit_move(out, std::move(tactic_name), target_func, std::move(cand),
              subgraph_id, std::move(mutated_funcs), priority,
              std::move(rationale), domains_mask);
}

// Orthogonal tactic factories registered in `tactics/Registry.cpp`.
std::unique_ptr<ScheduleTactic> make_fuse_subgraph_tactic();
std::unique_ptr<ScheduleTactic> make_parallelize_reduction_tactic();
std::unique_ptr<ScheduleTactic> make_place_func_tactic();
std::unique_ptr<ScheduleTactic> make_reorder_storage_tactic();
std::unique_ptr<ScheduleTactic> make_schedule_pyramid_tactic();
std::unique_ptr<ScheduleTactic> make_split_consumers_tactic();
std::unique_ptr<ScheduleTactic> make_stage_operand_tactic();
std::unique_ptr<ScheduleTactic> make_tile_reduction_tactic();
std::unique_ptr<ScheduleTactic> make_tune_execution_tactic();
std::unique_ptr<ScheduleTactic> make_tune_loops_tactic();

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TACTICS_TACTIC_HELPERS_H
