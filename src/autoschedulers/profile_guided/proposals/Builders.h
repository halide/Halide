#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_BUILDERS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_BUILDERS_H

// Reusable single-Func `EditOp` `Proposal` builders plus analytical cost-delta and loop-sizing
// helpers shared across the 4 stratified decision trees (`Topology`, `Residency`, `Mapping`, `Envelope`).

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

// Shared loop-query, sizing, `EditOp` construction, and analytical delta utilities.
inline const FuncNode *edge_producer_node(const FuncGraphInfo &dag, const EdgeFootprint &ef) {
    return ef.producer_idx != kInvalidFuncId ?
               dag.node_at(ef.producer_idx) :
               dag.node_at(dag.find_node_index(ef.producer_name));
}

int compute_sliding_fold_factor(int64_t min_rows, int64_t dim_extent, int max_fold);

std::string find_serial_rvar_loop(const FuncNode &node,
                                  const TraceReport *trace,
                                  const StageScheduleSpec &st,
                                  bool from_outer = true);

std::string find_simulated_loop(const SimulatedStage &sim,
                                LoopAnnotation ann,
                                bool from_outer = false);

std::vector<BoundExtentSpec> make_sliced_extents(const FuncNode &pnode,
                                                 const std::vector<int64_t> &pbox,
                                                 int max_extent);

void bind_sliced_extents(FuncScheduleSpec &fs,
                         const FuncNode &pnode,
                         const std::vector<int64_t> &pbox,
                         int max_extent);

StagingSpec make_split_cone_spec(std::vector<std::string> consumers,
                                 std::string anchor_func,
                                 std::string compute_var,
                                 std::string store_var,
                                 MemoryType mem_type,
                                 int vec_lanes,
                                 bool hoist_storage,
                                 uint64_t est_bytes = 0,
                                 int bx = 16,
                                 int by = 8);

// Concise `EditOp` factory helpers eliminating multi-line struct boilerplate across the 4 trees.
inline PlaceComputeAtOp make_compute_at_op(int func_idx,
                                           std::string host_func,
                                           std::string compute_var,
                                           MemoryType mem_type = MemoryType::Auto,
                                           bool hoist_storage = false,
                                           bool retile_after = false,
                                           bool retile_gpu_shared = false,
                                           FusionDepth retile_depth = FusionDepth::OuterTileComputeAt,
                                           std::vector<int64_t> retile_box = {},
                                           uint32_t add_lock_mask = ScheduleLock::None) {
    PlaceComputeAtOp op;
    op.func_idx = func_idx;
    op.host_func = std::move(host_func);
    op.compute_var = std::move(compute_var);
    op.mem_type = mem_type;
    op.hoist_storage = hoist_storage;
    op.retile_after = retile_after;
    op.retile_gpu_shared = retile_gpu_shared;
    op.retile_depth = retile_depth;
    op.retile_box = std::move(retile_box);
    op.add_lock_mask = add_lock_mask;
    return op;
}

inline PlaceComputeAtOp make_sliding_op(int func_idx,
                                        std::string host_func,
                                        std::string store_var,
                                        std::string compute_var,
                                        std::string fold_dim = {},
                                        int fold_factor = 0,
                                        bool async_producer = false) {
    PlaceComputeAtOp op;
    op.func_idx = func_idx;
    op.host_func = std::move(host_func);
    op.store_var = std::move(store_var);
    op.compute_var = std::move(compute_var);
    op.fold_dim = std::move(fold_dim);
    op.fold_factor = fold_factor;
    op.async_producer = async_producer;
    return op;
}

inline BindStorageOp make_bounds_op(int func_idx, std::vector<BoundExtentSpec> bounds) {
    BindStorageOp op;
    op.func_idx = func_idx;
    op.bound_extents = std::move(bounds);
    op.replace_bounds = true;
    return op;
}

inline BindStorageOp make_storage_order_op(int func_idx,
                                           std::vector<std::string> order,
                                           std::string align_dim = {},
                                           int align_modulus = 0) {
    BindStorageOp op;
    op.func_idx = func_idx;
    op.storage_order = std::move(order);
    op.align_dim = std::move(align_dim);
    op.align_modulus = align_modulus;
    return op;
}

inline SetLoopBindingsOp make_mem_type_op(int func_idx, MemoryType mem) {
    SetLoopBindingsOp op;
    op.func_idx = func_idx;
    op.mem_override = mem;
    return op;
}

inline SetLoopBindingsOp make_func_dir_op(int func_idx, TargetDirective dir) {
    SetLoopBindingsOp op;
    op.func_idx = func_idx;
    op.func_directives.push_back(std::move(dir));
    return op;
}

inline SetLoopBindingsOp make_stage_dir_op(int func_idx, int stage_idx, TargetDirective dir) {
    SetLoopBindingsOp op;
    op.func_idx = func_idx;
    op.stage_idx = stage_idx;
    op.stage_directives.push_back(std::move(dir));
    return op;
}

void append_stage_plan_ops(int func_idx,
                           const FuncScheduleSpec &synthesized,
                           std::vector<EditOp> &edits,
                           uint32_t add_lock_mask = ScheduleLock::None);

std::vector<EditOp> synthesize_stage_plan_edits(const TacticContext &ctx,
                                                const FuncNode &node,
                                                const FuncScheduleSpec &orig,
                                                const CPUCandidateConfig &ccfg,
                                                const GPUCandidateConfig &gcfg,
                                                const std::vector<int64_t> *box = nullptr);

std::vector<EditOp> synthesize_rdom_update_edits(const TacticContext &ctx,
                                                 const FuncNode &node,
                                                 const FuncScheduleSpec &orig,
                                                 const CPUCandidateConfig &ccfg,
                                                 const GPUCandidateConfig &gcfg,
                                                 int required_atomic_stage = -1);

// Physics-grounded analytical `estimated_delta_ns` estimators (negative = faster than `base_tree`).
double stage_est_ns(const TacticContext &ctx, const FuncNode &node);
double materialization_delta_ns(const TacticContext &ctx, int64_t bytes, double scale = 1.0);
double tier_staging_delta_ns(const TacticContext &ctx,
                             uint64_t staged_bytes,
                             double reuse_factor = 2.0);
double compute_unit_delta_ns(const TacticContext &ctx,
                             const FuncNode &node,
                             const ComputeUnitSpec &unit);
double parallelism_delta_ns(const TacticContext &ctx,
                            const FuncNode &node,
                            int64_t old_par,
                            int64_t new_par);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_BUILDERS_H
