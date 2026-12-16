#include "proposals/Builders.h"

#include "analysis/Dataflow.h"
#include "schedule/Simulation.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

Proposal make_base_proposal(ProposalKind kind,
                            std::string tactic_name,
                            const FuncNode &node,
                            int subgraph_id,
                            std::set<std::string> mutated_funcs,
                            double priority_delta_ns,
                            std::string rationale,
                            uint32_t domains_mask) {
    Proposal p;
    p.kind = kind;
    p.tactic_name = std::move(tactic_name);
    p.target_func = node.name;
    p.target_func_idx = node.topo_index;
    p.subgraph_id = subgraph_id;
    p.estimated_delta_ns = priority_delta_ns;
    p.domains_mask = domains_mask;
    p.mutated_funcs = std::move(mutated_funcs);
    p.rationale = std::move(rationale);
    return p;
}

}  // namespace

void propose_inline_func(std::vector<Proposal> &out,
                         std::string tactic_name,
                         const FuncNode &node,
                         double priority_delta_ns,
                         std::string rationale,
                         bool clear_compute_with) {
    Proposal p = make_base_proposal(
        ProposalKind::Inline, std::move(tactic_name), node, node.subgraph_id, {node.name},
        priority_delta_ns, std::move(rationale), ScheduleLock::Placement | ScheduleLock::Stages);
    if (clear_compute_with) {
        p.flags |= ProposalFlags::ClearComputeWith;
    }
    out.push_back(std::move(p));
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
    Proposal p = make_base_proposal(
        ProposalKind::ComputeAt, std::move(tactic_name), node, subgraph_id, {node.name, host_name},
        priority_delta_ns, std::move(rationale), domains_mask);
    p.host_func = host_name;
    p.compute_var = at_var;
    p.mem_type = mem_type;
    if (hoist_storage) {
        p.flags |= ProposalFlags::HoistStorage;
    }
    if (clear_compute_with) {
        p.flags |= ProposalFlags::ClearComputeWith;
    }
    if (clear_bound_extents) {
        p.flags |= ProposalFlags::ClearBoundExtents;
    }
    out.push_back(std::move(p));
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
    Proposal p = make_base_proposal(
        ProposalKind::SlidingWindow, std::move(tactic_name), node, subgraph_id, {node.name, host_name},
        priority_delta_ns, std::move(rationale), domains_mask);
    p.host_func = host_name;
    p.store_var = store_var;
    p.compute_var = compute_var;
    p.dim_var = fold_dim;
    p.factor = fold_factor;
    if (clear_compute_with) {
        p.flags |= ProposalFlags::ClearComputeWith;
    }
    out.push_back(std::move(p));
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
    Proposal p = make_base_proposal(
        ProposalKind::StorageLayout, std::move(tactic_name), node, node.subgraph_id, {node.name},
        priority_delta_ns, std::move(rationale), ScheduleLock::Storage);
    p.storage_order = std::move(storage_order);
    p.dim_var = std::move(align_dim);
    p.factor = align_modulus;
    if (reset_storage_order) {
        p.flags |= ProposalFlags::ResetStorageOrder;
    }
    if (clear_alignment) {
        p.flags |= ProposalFlags::ClearAlignment;
    }
    out.push_back(std::move(p));
}

void propose_stage_loops_func(std::vector<Proposal> &out,
                              std::string tactic_name,
                              const FuncNode &node,
                              StageScheduleSpec stage_plan,
                              double priority_delta_ns,
                              std::string rationale,
                              uint32_t domains_mask,
                              bool clear_compute_with) {
    Proposal p = make_base_proposal(
        ProposalKind::StageLoops, std::move(tactic_name), node, node.subgraph_id, {node.name},
        priority_delta_ns, std::move(rationale), domains_mask);
    p.stage_plan = std::move(stage_plan);
    if (clear_compute_with) {
        p.flags |= ProposalFlags::ClearComputeWith;
    }
    out.push_back(std::move(p));
}

void propose_never_partition_func(std::vector<Proposal> &out,
                                  std::string tactic_name,
                                  const FuncNode &node,
                                  bool enable,
                                  double priority_delta_ns,
                                  std::string rationale) {
    Proposal p = make_base_proposal(
        ProposalKind::NeverPartition, std::move(tactic_name), node, node.subgraph_id, {node.name},
        priority_delta_ns, std::move(rationale), ScheduleLock::Stages);
    if (enable) {
        p.flags |= ProposalFlags::Enable;
    }
    out.push_back(std::move(p));
}

void propose_prefetch_func(std::vector<Proposal> &out,
                           std::string tactic_name,
                           const FuncNode &node,
                           int stage_idx,
                           PrefetchSpec spec,
                           double priority_delta_ns,
                           std::string rationale) {
    Proposal p = make_base_proposal(
        ProposalKind::Prefetch, std::move(tactic_name), node, node.subgraph_id, {node.name},
        priority_delta_ns, std::move(rationale), ScheduleLock::Stages);
    p.stage_idx = stage_idx;
    p.prefetch = std::move(spec);
    out.push_back(std::move(p));
}

void propose_target_directive_func(std::vector<Proposal> &out,
                                   std::string tactic_name,
                                   const FuncNode &node,
                                   TargetDirective directive,
                                   double priority_delta_ns,
                                   std::string rationale,
                                   uint32_t domains_mask) {
    Proposal p = make_base_proposal(
        ProposalKind::TargetDirective, std::move(tactic_name), node, node.subgraph_id, {node.name},
        priority_delta_ns, std::move(rationale), domains_mask);
    p.directive = std::move(directive);
    out.push_back(std::move(p));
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
    Proposal p = make_base_proposal(
        ProposalKind::RFactor, std::move(tactic_name), node, node.subgraph_id, {node.name},
        priority_delta_ns, std::move(rationale), ScheduleLock::Stages | ScheduleLock::SplitFactors);
    p.stage_idx = stage_idx;
    p.dim_var = std::move(rvar_name);
    p.factor = factor;
    if (vectorize_intermediate) {
        p.flags |= ProposalFlags::VectorizeIntermediate;
    }
    out.push_back(std::move(p));
}

void propose_self_wrapper_func(std::vector<Proposal> &out,
                               std::string tactic_name,
                               const FuncNode &node,
                               std::string outer_var,
                               MemoryType mem_type,
                               int vec_lanes,
                               double priority_delta_ns,
                               std::string rationale) {
    Proposal p = make_base_proposal(
        ProposalKind::SelfWrapper, std::move(tactic_name), node, node.subgraph_id, {node.name},
        priority_delta_ns, std::move(rationale), ScheduleLock::Placement | ScheduleLock::Storage);
    p.compute_var = std::move(outer_var);
    p.mem_type = mem_type;
    p.factor = vec_lanes;
    out.push_back(std::move(p));
}

void propose_root_keep_loops_func(std::vector<Proposal> &out,
                                  std::string tactic_name,
                                  const FuncNode &node,
                                  std::set<std::string> mutated_funcs,
                                  bool parallelize_outermost,
                                  double priority_delta_ns,
                                  std::string rationale,
                                  bool clear_compute_with) {
    Proposal p = make_base_proposal(
        ProposalKind::RootKeepLoops, std::move(tactic_name), node, node.subgraph_id,
        std::move(mutated_funcs), priority_delta_ns, std::move(rationale), ScheduleLock::Placement);
    if (parallelize_outermost) {
        p.flags |= ProposalFlags::ParallelizeOutermost;
    }
    if (clear_compute_with) {
        p.flags |= ProposalFlags::ClearComputeWith;
    }
    out.push_back(std::move(p));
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

void bind_sliced_extents(FuncScheduleSpec &fs,
                         const FuncNode &pnode,
                         const std::vector<int64_t> &pbox,
                         int max_extent) {
    fs.bound_extents.clear();
    const std::vector<std::string> p_args = get_pure_storage_args(pnode);
    for (size_t d = 0; d < p_args.size() && d < pbox.size() && d < pnode.root_bounds.size(); ++d) {
        if (pbox[d] >= 1 && pbox[d] < pnode.root_bounds[d].extent_est &&
            pbox[d] <= max_extent) {
            fs.bound_extents.push_back(BoundExtentSpec{p_args[d], static_cast<int>(pbox[d])});
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
