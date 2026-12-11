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
                     DominanceLatticeLevel level);

void retile_attached_gpu_shared(FuncScheduleSpec &spec,
                                const FuncNode &node,
                                const TacticalContext &ctx,
                                const std::vector<int64_t> &compute_box,
                                const FuncScheduleSpec *host_spec = nullptr);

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

// Individual tactic factories registered in `tactics/Registry.cpp`.
std::unique_ptr<ScheduleTactic> make_accumulator_blocking_tactic();
std::unique_ptr<ScheduleTactic> make_async_shared_copy_tactic();
std::unique_ptr<ScheduleTactic> make_atomic_reduction_tactic();
std::unique_ptr<ScheduleTactic> make_block_register_accumulator_tactic();
std::unique_ptr<ScheduleTactic> make_cache_block_tiling_tactic();
std::unique_ptr<ScheduleTactic> make_contraction_micro_kernel_tactic();
std::unique_ptr<ScheduleTactic> make_double_stage_register_tactic();
std::unique_ptr<ScheduleTactic> make_edge_operand_staging_tactic();
std::unique_ptr<ScheduleTactic> make_execution_tuning_tactic();
std::unique_ptr<ScheduleTactic> make_external_gather_staging_tactic();
std::unique_ptr<ScheduleTactic> make_gather_scatter_layout_tactic();
std::unique_ptr<ScheduleTactic> make_gather_split_cone_tactic();
std::unique_ptr<ScheduleTactic> make_gpu_thread_coarsening_tactic();
std::unique_ptr<ScheduleTactic> make_group_merge_tactic();
std::unique_ptr<ScheduleTactic> make_guard_synthesis_tactic();
std::unique_ptr<ScheduleTactic> make_inward_fusion_tactic();
std::unique_ptr<ScheduleTactic> make_lca_ladder_step_tactic();
std::unique_ptr<ScheduleTactic> make_memory_tier_promotion_tactic();
std::unique_ptr<ScheduleTactic> make_outward_hoist_tactic();
std::unique_ptr<ScheduleTactic> make_recompute_or_store_tactic();
std::unique_ptr<ScheduleTactic> make_rfactor_reduction_tactic();
std::unique_ptr<ScheduleTactic> make_root_parallel_fuse_tactic();
std::unique_ptr<ScheduleTactic> make_rvar_chunking_tactic();
std::unique_ptr<ScheduleTactic> make_rvar_slice_staging_tactic();
std::unique_ptr<ScheduleTactic> make_scatter_privatization_tactic();
std::unique_ptr<ScheduleTactic> make_sibling_fusion_tactic();
std::unique_ptr<ScheduleTactic> make_slice_pyramid_hoist_tactic();
std::unique_ptr<ScheduleTactic> make_sliding_ring_fold_tactic();
std::unique_ptr<ScheduleTactic> make_soft_cut_clone_tactic();
std::unique_ptr<ScheduleTactic> make_subgraph_fusion_lattice_tactic();
std::unique_ptr<ScheduleTactic> make_tile_and_unroll_tactic();
std::unique_ptr<ScheduleTactic> make_utilization_and_tail_tactic();
std::unique_ptr<ScheduleTactic> make_vector_and_locality_tactic();

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TACTICS_TACTIC_HELPERS_H
