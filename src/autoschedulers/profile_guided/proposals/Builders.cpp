#include "proposals/Builders.h"

#include "analysis/Dataflow.h"
#include "estimates/Estimates.h"
#include "schedule/Simulation.h"
#include "synthesis/Reduction.h"
#include "synthesis/Tiling.h"

#include <algorithm>
#include <cmath>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

void push_single_op(std::vector<Proposal> &out,
                    DecisionStage stage,
                    std::string tactic_name,
                    const FuncNode &node,
                    int subgraph_id,
                    std::set<std::string> mutated_funcs,
                    double est_delta_ns,
                    std::string rationale,
                    uint32_t domains_mask,
                    bool clear_compute_with,
                    EditOp op) {
    Proposal p;
    p.stage = stage;
    p.tactic_name = std::move(tactic_name);
    p.target_func = node.name;
    p.subgraph_id = subgraph_id;
    p.estimated_delta_ns = est_delta_ns;
    p.domains_mask = domains_mask;
    p.mutated_funcs = std::move(mutated_funcs);
    p.rationale = std::move(rationale);
    p.clear_compute_with_on_targets = clear_compute_with;
    p.edits.push_back(std::move(op));
    out.push_back(std::move(p));
}

}  // namespace

void propose_inline_func(std::vector<Proposal> &out,
                         std::string tactic_name,
                         const FuncNode &node,
                         double priority_delta_ns,
                         std::string rationale,
                         bool clear_compute_with) {
    push_single_op(out, DecisionStage::Topology, std::move(tactic_name), node, node.subgraph_id,
                   {node.name}, priority_delta_ns, std::move(rationale),
                   ScheduleLock::Placement | ScheduleLock::Stages, clear_compute_with,
                   PlaceInlineOp{node.topo_index});
}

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
                             uint32_t domains_mask,
                             bool clear_compute_with,
                             bool clear_bound_extents) {
    PlaceComputeAtOp op;
    op.func_idx = node.topo_index;
    op.host_func = host_name;
    op.compute_var = at_var;
    op.mem_type = mem_type;
    op.hoist_storage = hoist_storage;
    op.clear_bound_extents = clear_bound_extents;
    push_single_op(out, DecisionStage::Topology, std::move(tactic_name), node, subgraph_id,
                   {node.name, host_name}, priority_delta_ns, std::move(rationale), domains_mask,
                   clear_compute_with, std::move(op));
}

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
                                 uint32_t domains_mask,
                                 bool clear_compute_with) {
    PlaceComputeAtOp op;
    op.func_idx = node.topo_index;
    op.host_func = host_name;
    op.compute_var = compute_var;
    op.store_var = store_var;
    op.fold_dim = fold_dim;
    op.fold_factor = fold_factor;
    push_single_op(out, DecisionStage::Topology, std::move(tactic_name), node, subgraph_id,
                   {node.name, host_name}, priority_delta_ns, std::move(rationale), domains_mask,
                   clear_compute_with, std::move(op));
}

void propose_storage_layout_func(std::vector<Proposal> &out,
                                 std::string tactic_name,
                                 const FuncNode &node,
                                 std::vector<std::string> storage_order,
                                 std::string align_dim,
                                 int align_modulus,
                                 bool reset_storage_order,
                                 bool clear_alignment,
                                 double priority_delta_ns,
                                 std::string rationale) {
    BindStorageOp op;
    op.func_idx = node.topo_index;
    op.storage_order = std::move(storage_order);
    op.align_dim = std::move(align_dim);
    op.align_modulus = align_modulus;
    op.reset_storage_order = reset_storage_order;
    op.clear_alignment = clear_alignment;
    push_single_op(out, DecisionStage::Residency, std::move(tactic_name), node, node.subgraph_id,
                   {node.name}, priority_delta_ns, std::move(rationale), ScheduleLock::Storage,
                   /*clear_compute_with=*/false, std::move(op));
}

void propose_stage_loops_func(std::vector<Proposal> &out,
                              std::string tactic_name,
                              const FuncNode &node,
                              StageScheduleSpec stage_plan,
                              double priority_delta_ns,
                              std::string rationale,
                              uint32_t domains_mask,
                              bool clear_compute_with) {
    SetStagePlanOp op;
    op.func_idx = node.topo_index;
    op.plan = std::move(stage_plan);
    push_single_op(out, DecisionStage::Mapping, std::move(tactic_name), node, node.subgraph_id,
                   {node.name}, priority_delta_ns, std::move(rationale), domains_mask,
                   clear_compute_with, std::move(op));
}

void propose_never_partition_func(std::vector<Proposal> &out,
                                  std::string tactic_name,
                                  const FuncNode &node,
                                  bool enable,
                                  double priority_delta_ns,
                                  std::string rationale) {
    push_single_op(out, DecisionStage::Envelope, std::move(tactic_name), node, node.subgraph_id,
                   {node.name}, priority_delta_ns, std::move(rationale), ScheduleLock::Stages,
                   /*clear_compute_with=*/false, SetNeverPartitionOp{node.topo_index, enable});
}

void propose_prefetch_func(std::vector<Proposal> &out,
                           std::string tactic_name,
                           const FuncNode &node,
                           int stage_idx,
                           PrefetchSpec spec,
                           double priority_delta_ns,
                           std::string rationale) {
    push_single_op(out, DecisionStage::Envelope, std::move(tactic_name), node, node.subgraph_id,
                   {node.name}, priority_delta_ns, std::move(rationale), ScheduleLock::Stages,
                   /*clear_compute_with=*/false,
                   AddPrefetchOp{node.topo_index, stage_idx, std::move(spec)});
}

void propose_target_directive_func(std::vector<Proposal> &out,
                                   std::string tactic_name,
                                   const FuncNode &node,
                                   TargetDirective directive,
                                   double priority_delta_ns,
                                   std::string rationale,
                                   uint32_t domains_mask) {
    SetLoopBindingsOp op;
    op.func_idx = node.topo_index;
    op.func_directives.push_back(std::move(directive));
    push_single_op(out, DecisionStage::Envelope, std::move(tactic_name), node, node.subgraph_id,
                   {node.name}, priority_delta_ns, std::move(rationale), domains_mask,
                   /*clear_compute_with=*/false, std::move(op));
}

void propose_rfactor_func(std::vector<Proposal> &out,
                          std::string tactic_name,
                          const FuncNode &node,
                          int stage_idx,
                          std::string rvar_name,
                          int factor,
                          bool vectorize_intermediate,
                          double priority_delta_ns,
                          std::string rationale) {
    push_single_op(out, DecisionStage::Mapping, std::move(tactic_name), node, node.subgraph_id,
                   {node.name}, priority_delta_ns, std::move(rationale),
                   ScheduleLock::Stages | ScheduleLock::SplitFactors, /*clear_compute_with=*/false,
                   SetRFactorOp{node.topo_index, stage_idx, std::move(rvar_name), factor,
                                vectorize_intermediate});
}

void propose_self_wrapper_func(std::vector<Proposal> &out,
                               std::string tactic_name,
                               const FuncNode &node,
                               std::string outer_var,
                               MemoryType mem_type,
                               int vec_lanes,
                               double priority_delta_ns,
                               std::string rationale) {
    StagingSpec sw;
    sw.kind = StagingKind::SelfWrapRoot;
    sw.consumer_funcs = node.consumers;
    sw.compute_at_var = std::move(outer_var);
    sw.memory_type = mem_type;
    sw.vec_lanes = (std::max)(1, vec_lanes);
    push_single_op(out, DecisionStage::Mapping, std::move(tactic_name), node, node.subgraph_id,
                   {node.name}, priority_delta_ns, std::move(rationale),
                   ScheduleLock::Placement | ScheduleLock::Storage, /*clear_compute_with=*/false,
                   AddStagingOp{node.topo_index, std::move(sw)});
}

void propose_root_keep_loops_func(std::vector<Proposal> &out,
                                  std::string tactic_name,
                                  const FuncNode &node,
                                  std::set<std::string> mutated_funcs,
                                  bool parallelize_outermost,
                                  double priority_delta_ns,
                                  std::string rationale,
                                  bool clear_compute_with) {
    push_single_op(out, DecisionStage::Topology, std::move(tactic_name), node, node.subgraph_id,
                   std::move(mutated_funcs), priority_delta_ns, std::move(rationale),
                   ScheduleLock::Placement, clear_compute_with,
                   PlaceRootOp{node.topo_index, /*keep_loops=*/true, parallelize_outermost});
}

int compute_sliding_fold_factor(int64_t min_rows, int64_t dim_extent, int max_fold) {
    int fold_f = 2;
    while (fold_f < min_rows && fold_f < max_fold) {
        fold_f *= 2;
    }
    return (fold_f >= min_rows && dim_extent > fold_f * 2) ? fold_f : 0;
}

std::string find_serial_rvar_loop(const FuncNode &node,
                                  const TraceReport *trace,
                                  const StageScheduleSpec &st,
                                  bool from_outer) {
    const SimulatedStage sim = simulate_stage_loops(node, trace, st);
    if (!sim.valid) {
        return {};
    }
    const size_t n = sim.inner_to_outer.size();
    for (size_t i = 0; i < n; ++i) {
        const size_t k = from_outer ? (n - 1 - i) : i;
        const SimulatedLoop &sl = sim.inner_to_outer[k];
        if (sl.is_rvar && sl.annotation == LoopAnnotation::Serial) {
            return sl.var;
        }
    }
    return {};
}

std::string find_simulated_loop(const SimulatedStage &sim,
                                LoopAnnotation ann,
                                bool from_outer) {
    if (!sim.valid) {
        return {};
    }
    const size_t n = sim.inner_to_outer.size();
    for (size_t i = 0; i < n; ++i) {
        const size_t k = from_outer ? (n - 1 - i) : i;
        if (sim.inner_to_outer[k].annotation == ann) {
            return sim.inner_to_outer[k].var;
        }
    }
    return {};
}

std::vector<BoundExtentSpec> make_sliced_extents(const FuncNode &pnode,
                                                 const std::vector<int64_t> &pbox,
                                                 int max_extent) {
    std::vector<BoundExtentSpec> out;
    const std::vector<std::string> p_args = get_pure_storage_args(pnode);
    for (size_t d = 0; d < p_args.size() && d < pbox.size() && d < pnode.root_bounds.size(); ++d) {
        if (pbox[d] >= 1 && pbox[d] < pnode.root_bounds[d].extent_est && pbox[d] <= max_extent) {
            out.push_back(BoundExtentSpec{p_args[d], static_cast<int>(pbox[d])});
        }
    }
    return out;
}

void bind_sliced_extents(FuncScheduleSpec &fs,
                         const FuncNode &pnode,
                         const std::vector<int64_t> &pbox,
                         int max_extent) {
    fs.bound_extents = make_sliced_extents(pnode, pbox, max_extent);
}

StagingSpec make_split_cone_spec(std::vector<std::string> consumers,
                                 std::string anchor_func,
                                 std::string compute_var,
                                 std::string store_var,
                                 MemoryType mem_type,
                                 int vec_lanes,
                                 bool hoist_storage,
                                 uint64_t est_bytes,
                                 int bx,
                                 int by) {
    StagingSpec vn;
    vn.kind = StagingKind::SplitCone;
    vn.consumer_funcs = std::move(consumers);
    vn.anchor_func = std::move(anchor_func);
    vn.compute_at_var = std::move(compute_var);
    vn.store_at_var = std::move(store_var);
    vn.memory_type = mem_type;
    vn.vec_lanes = (std::max)(1, vec_lanes);
    vn.hoist_storage = hoist_storage;
    vn.est_bytes = est_bytes;
    vn.bx = bx;
    vn.by = by;
    return vn;
}

void append_stage_plan_ops(int func_idx,
                           const FuncScheduleSpec &synthesized,
                           std::vector<EditOp> &edits,
                           uint32_t add_lock_mask) {
    if (!synthesized.bound_extents.empty()) {
        edits.push_back(make_bounds_op(func_idx, synthesized.bound_extents));
    }
    for (size_t i = 0; i < synthesized.stages.size(); ++i) {
        SetStagePlanOp op;
        op.func_idx = func_idx;
        op.plan = synthesized.stages[i];
        if (i + 1 == synthesized.stages.size()) {
            op.tile_x = synthesized.tile_x;
            op.tile_y = synthesized.tile_y;
            op.tile_extents = synthesized.tile_extents;
            op.unroll_factor = synthesized.unroll_factor;
            op.add_lock_mask = add_lock_mask;
        }
        edits.push_back(std::move(op));
    }
}

std::vector<EditOp> synthesize_stage_plan_edits(const TacticContext &ctx,
                                                const FuncNode &node,
                                                const FuncScheduleSpec &orig,
                                                const CPUCandidateConfig &ccfg,
                                                const GPUCandidateConfig &gcfg,
                                                const std::vector<int64_t> *box) {
    FuncScheduleSpec scratch = orig;
    apply_stage_schedules(scratch, node, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                          ccfg, gcfg, ctx.tuning.grammar, box);
    std::vector<EditOp> edits;
    append_stage_plan_ops(node.topo_index, scratch, edits);
    return edits;
}

std::vector<EditOp> synthesize_rdom_update_edits(const TacticContext &ctx,
                                                 const FuncNode &node,
                                                 const FuncScheduleSpec &orig,
                                                 const CPUCandidateConfig &ccfg,
                                                 const GPUCandidateConfig &gcfg,
                                                 int required_atomic_stage) {
    FuncScheduleSpec scratch = orig;
    scratch.stages.erase(
        std::remove_if(scratch.stages.begin(), scratch.stages.end(),
                       [](const StageScheduleSpec &s) { return s.stage_index >= 1; }),
        scratch.stages.end());
    apply_rdom_decomposition(scratch, node, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                             ccfg, gcfg, ctx.tuning.grammar);
    if (required_atomic_stage >= 1) {
        const StageScheduleSpec *nst = find_stage_spec(scratch, required_atomic_stage);
        if (nst == nullptr || !nst->use_atomic) {
            return {};
        }
    }
    std::vector<EditOp> edits;
    for (const StageScheduleSpec &ust : scratch.stages) {
        if (ust.stage_index >= 1) {
            edits.push_back(SetStagePlanOp{node.topo_index, ust});
        }
    }
    return edits;
}

double stage_est_ns(const TacticContext &ctx, const FuncNode &node) {
    if (ctx.estimate != nullptr) {
        if (const FuncEstimate *fe = ctx.estimate->find(node.topo_index);
            fe != nullptr && fe->est_ns > 0.0) {
            return fe->est_ns;
        }
    }
    const int workers = ctx.hw_model.caps.is_gpu ?
                            (std::max)(1, ctx.hw_model.raw_profile.gpu.compute_units) :
                            (std::max)(1, ctx.hw_model.raw_profile.core_topology.effective_threads());
    return (std::max)(1.0, ctx.hw_model.costs.serial_time_ns(
                               total_node_work_ops(node), node.estimated_root_bytes) /
                               static_cast<double>(workers));
}

double materialization_delta_ns(const TacticContext &ctx, int64_t bytes, double scale) {
    const double base_ns = root_materialization_ns(ctx.hw_model, (std::max)(int64_t{64}, bytes));
    const double launch_ns = ctx.hw_model.caps.is_gpu ? ctx.hw_model.costs.launch_or_barrier_ns : 0.0;
    return -scale * (base_ns + launch_ns);
}

double tier_staging_delta_ns(const TacticContext &ctx, uint64_t staged_bytes, double reuse_factor) {
    const double eff_reuse = (std::max)(1.25, reuse_factor);
    const double dram_bw = (std::max)(1e-3, ctx.hw_model.costs.dram_bw_bytes_per_ns);
    const double fast_bw = (std::max)(dram_bw * 2.0, ctx.hw_model.costs.l1_bw_bytes_per_ns);
    const double bytes = static_cast<double>((std::max)(uint64_t{64}, staged_bytes));
    return -(eff_reuse - 1.0) * bytes * (1.0 / dram_bw - 1.0 / fast_bw);
}

double compute_unit_delta_ns(const TacticContext &ctx,
                             const FuncNode &node,
                             const ComputeUnitSpec &unit) {
    const double cur_ns = stage_est_ns(ctx, node);
    const double base_tput = (std::max)(1e-3, ctx.hw_model.costs.sustained_alu_ops_per_ns);
    const double unit_tput = (std::max)(base_tput * 1.25, unit.throughput_ops_per_ns);
    const double gain = std::clamp(1.0 - base_tput / unit_tput, 0.20, 0.90);
    return -cur_ns * gain + materialization_delta_ns(ctx, node.estimated_root_bytes, 0.5);
}

double parallelism_delta_ns(const TacticContext &ctx,
                            const FuncNode &node,
                            int64_t old_par,
                            int64_t new_par) {
    const double cur_ns = stage_est_ns(ctx, node);
    const double p0 = static_cast<double>((std::max)(int64_t{1}, old_par));
    const double p1 = static_cast<double>((std::max)(p0 + 1.0, static_cast<double>(new_par)));
    return -cur_ns * std::clamp(1.0 - p0 / p1, 0.10, 0.90);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
