#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_BUILDERS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_BUILDERS_H

// Reusable plain-data `Proposal` builders wrapping Level-A `synthesis/Rewrites` primitives,
// plus small loop-query / sizing utilities shared across `proposals/*Proposals.cpp`.
//
// What they do:
//   - Construct declarative `Proposal` records (`ProposalKind` + `ProposalFlags` bitmask) for
//     single-Func placement, storage layout, loop nest, execution hint, and reduction edits.
// How they do it:
//   - Populate `target_func`, `target_func_idx`, `subgraph_id`, `mutated_funcs`, `domains_mask`,
//     and modifier flags uniformly without cloning `ScheduleTree` during `Propose`.
// Results:
//   - Each `propose_*_func` appends one `Proposal` to `out`, later materialized by
//     `synthesize_proposal` and legalized/deduplicated by `run_tactic_pipeline`.

#include "proposals/Proposals.h"

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

void propose_inline_func(std::vector<Proposal> &out,
                         std::string tactic_name,
                         const FuncNode &node,
                         double priority_delta_ns,
                         std::string rationale,
                         bool clear_compute_with = false);

void propose_compute_at_func(std::vector<Proposal> &out,
                             std::string tactic_name,
                             const FuncNode &node,
                             int subgraph_id,
                             const std::string &host_name,
                             const std::string &at_var,
                             MemoryType mem_type,
                             bool hoist_storage,
                             double priority_delta_ns,
                             std::string rationale,
                             uint32_t domains_mask = ScheduleLock::Placement,
                             bool clear_compute_with = false,
                             bool clear_bound_extents = false);

void propose_sliding_window_func(std::vector<Proposal> &out,
                                 std::string tactic_name,
                                 const FuncNode &node,
                                 int subgraph_id,
                                 const std::string &host_name,
                                 const std::string &store_var,
                                 const std::string &compute_var,
                                 const std::string &fold_dim,
                                 int fold_factor,
                                 double priority_delta_ns,
                                 std::string rationale,
                                 uint32_t domains_mask = ScheduleLock::Placement | ScheduleLock::Storage,
                                 bool clear_compute_with = false);

void propose_storage_layout_func(std::vector<Proposal> &out,
                                 std::string tactic_name,
                                 const FuncNode &node,
                                 std::vector<std::string> storage_order,
                                 std::string align_dim,
                                 int align_modulus,
                                 bool reset_storage_order,
                                 bool clear_alignment,
                                 double priority_delta_ns,
                                 std::string rationale);

void propose_stage_loops_func(std::vector<Proposal> &out,
                              std::string tactic_name,
                              const FuncNode &node,
                              StageScheduleSpec stage_plan,
                              double priority_delta_ns,
                              std::string rationale,
                              uint32_t domains_mask = ScheduleLock::Stages,
                              bool clear_compute_with = false);

void propose_never_partition_func(std::vector<Proposal> &out,
                                  std::string tactic_name,
                                  const FuncNode &node,
                                  bool enable,
                                  double priority_delta_ns,
                                  std::string rationale);

void propose_prefetch_func(std::vector<Proposal> &out,
                           std::string tactic_name,
                           const FuncNode &node,
                           int stage_idx,
                           PrefetchSpec spec,
                           double priority_delta_ns,
                           std::string rationale);

void propose_target_directive_func(std::vector<Proposal> &out,
                                   std::string tactic_name,
                                   const FuncNode &node,
                                   TargetDirective directive,
                                   double priority_delta_ns,
                                   std::string rationale,
                                   uint32_t domains_mask = ScheduleLock::Storage);

void propose_rfactor_func(std::vector<Proposal> &out,
                          std::string tactic_name,
                          const FuncNode &node,
                          int stage_idx,
                          std::string rvar_name,
                          int factor,
                          bool vectorize_intermediate,
                          double priority_delta_ns,
                          std::string rationale);

void propose_self_wrapper_func(std::vector<Proposal> &out,
                               std::string tactic_name,
                               const FuncNode &node,
                               std::string outer_var,
                               MemoryType mem_type,
                               int vec_lanes,
                               double priority_delta_ns,
                               std::string rationale);

void propose_root_keep_loops_func(std::vector<Proposal> &out,
                                  std::string tactic_name,
                                  const FuncNode &node,
                                  std::set<std::string> mutated_funcs,
                                  bool parallelize_outermost,
                                  double priority_delta_ns,
                                  std::string rationale,
                                  bool clear_compute_with = false);

// Shared small utilities eliminating repeated loop-search and sizing boilerplate across proposals.

// Returns the smallest power-of-two fold factor >= `min_rows` (up to `max_fold`) when
// `dim_extent > 2 * fold_factor`, or 0 when folding is not beneficial/valid.
int compute_sliding_fold_factor(int64_t min_rows, int64_t dim_extent, int max_fold);

// Returns the outermost (or innermost when `from_outer == false`) serial RVar loop name in `st`,
// or empty when `st` cannot be simulated or contains no serial RVar loop.
std::string find_serial_rvar_loop(const FuncNode &node,
                                  const TraceReport *trace,
                                  const StageScheduleSpec &st,
                                  bool from_outer = true);

// Returns the first loop in `sim` matching `ann` scanning outer-to-inner (`from_outer == true`)
// or inner-to-outer (`from_outer == false`), or empty when none matches.
std::string find_simulated_loop(const SimulatedStage &sim,
                                LoopAnnotation ann,
                                bool from_outer = false);

// Binds constant sliced pure dimensions of `pnode` (`1 <= pbox[d] < extent && <= max_extent`)
// onto `fs.bound_extents`, clearing any prior bounds first.
void bind_sliced_extents(FuncScheduleSpec &fs,
                         const FuncNode &pnode,
                         const std::vector<int64_t> &pbox,
                         int max_extent);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_BUILDERS_H
