#include "proposals/ExecutionProposals.h"

#include "analysis/Dataflow.h"
#include "proposals/Builders.h"
#include "schedule/Guards.h"
#include "schedule/Simulation.h"
#include "tactics/TacticSupport.h"

#include <algorithm>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

bool has_boundary_or_stencil_input(const FuncNode &node) {
    if (node.has_boundary_clamp_select || node.pyramid_octave >= 1) {
        return true;
    }
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (!ef.is_pointwise || ef.is_downsample || ef.is_upsample) {
            return true;
        }
    }
    return false;
}

std::string find_cpu_prefetch_scan_var(const FuncNode &node,
                                       const TraceReport *trace,
                                       const StageScheduleSpec &st0) {
    const SimulatedStage sim = simulate_stage_loops(node, trace, st0);
    if (!sim.valid || sim.inner_to_outer.size() < 2) {
        return {};
    }
    for (const SimulatedLoop &sl : sim.inner_to_outer) {
        if (!sl.is_rvar && sl.annotation == LoopAnnotation::Serial && sl.total_extent_est >= 4) {
            return sl.var;
        }
    }
    return {};
}

void propose_never_partition_and_prefetch(const TacticContext &ctx,
                                          const ScheduleTree &base_tree,
                                          const FuncNode &node,
                                          std::vector<Proposal> &out) {
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (!orig || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    if (!orig->never_partition_all && !orig->has_lock(ScheduleLock::Stages) &&
        has_boundary_or_stencil_input(node)) {
        propose_never_partition_func(
            out, "TuneExecution:NeverPartition", node, true, prio,
            "disabled boundary loop partitioning (never_partition_all) to shrink code size");
    }

    if (ctx.hw_model.caps.is_gpu || orig->placement != PlacementKind::ComputeRoot ||
        orig->has_lock(ScheduleLock::Stages) || !orig->stages[0].prefetches.empty()) {
        return;
    }
    const std::string scan_var = find_cpu_prefetch_scan_var(node, ctx.trace, orig->stages[0]);
    if (scan_var.empty()) {
        return;
    }
    const uint64_t l1_bytes = tier_budget_bytes(ctx, MemoryTierId::L1D);
    const int prefetch_offset = (std::max)(1, ctx.tuning.grammar.cpu_prefetch_offset);
    for (const std::string &pname : node.producers) {
        const FuncNode *pn = ctx.dag.find_node(pname);
        const FuncScheduleSpec *ps = pn ? base_tree.find_func(pn->name) : nullptr;
        if (!pn || !ps || is_extern_func(*pn) || ps->placement != PlacementKind::ComputeRoot ||
            static_cast<uint64_t>((std::max)(int64_t{0}, pn->estimated_root_bytes)) < l1_bytes) {
            continue;
        }
        propose_prefetch_func(
            out, "TuneExecution:InjectPrefetch", node, orig->stages[0].stage_index,
            PrefetchSpec{pn->name, scan_var, scan_var, prefetch_offset}, prio,
            "injected CPU prefetch of " + pn->name + " along " + scan_var +
                " to hide memory latency");
        break;
    }
}

void propose_specialize_guards(const TacticContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<Proposal> &out) {
    ScheduleTree guarded = base_tree;
    const uint64_t unguarded_hash = guarded.structural_hash();
    synthesize_fast_path_guards(guarded, ctx.dag, ctx.tuning.grammar);
    if (guarded.structural_hash() == unguarded_hash) {
        return;
    }
    std::set<std::string> mutated;
    int sg_id = 0;
    std::string first_fn;
    for (size_t i = 0; i < ctx.dag.nodes.size() && i < guarded.funcs.size(); ++i) {
        if (guarded.funcs[i].param_guards.size() != base_tree.funcs[i].param_guards.size()) {
            mutated.insert(ctx.dag.nodes[i].name);
            sg_id = ctx.dag.nodes[i].subgraph_id;
            if (first_fn.empty()) {
                first_fn = ctx.dag.nodes[i].name;
            }
        }
    }
    if (!mutated.empty()) {
        add_synthesized_proposal(
            out, "TuneExecution:SpecializeGuards", first_fn, std::move(guarded), sg_id,
            std::move(mutated), ctx.tuning.tactics.guard_synthesis_priority,
            "attached fast-path .specialize() guards for expected runtime extents and strides",
            ScheduleLock::Stages);
    }
}

void propose_seed_max_registers(const TacticContext &ctx,
                                const ScheduleTree &base_tree,
                                std::vector<Proposal> &out) {
    if (!ctx.hw_model.caps.supports_cuda_max_registers ||
        ctx.tuning.grammar.gpu_max_registers_candidates.empty()) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    const int seed_cap = ctx.tuning.grammar.gpu_max_registers_candidates[0];
    int emitted = 0;
    for (const FuncNode &node : ctx.dag.nodes) {
        if (emitted >= 2) {
            break;
        }
        if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
            is_extern_func(node) || node.stages.empty()) {
            continue;
        }
        const FuncScheduleSpec *spec = base_tree.find_func(node.name);
        if (!spec || spec->placement != PlacementKind::ComputeRoot ||
            spec->has_lock(ScheduleLock::Storage) || spec->max_registers() == seed_cap) {
            continue;
        }
        const bool high_reg_pressure =
            spec->unroll_factor >= 4 || total_node_alu_ops(node) >= 24 ||
            any_stage(node, [](const StageAnalysis &sa) {
                return sa.algebra.contraction.has_value();
            });
        if (!high_reg_pressure) {
            continue;
        }
        propose_target_directive_func(
            out, "TuneExecution:MaxRegisters", node,
            TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", seed_cap}, prio,
            "capped CUDA registers per thread to " + std::to_string(seed_cap) +
                " on high-register-pressure root kernel to raise SM occupancy");
        ++emitted;
    }
}

void propose_cegar_max_registers(const TacticContext &ctx,
                                 const ScheduleTree &base_tree,
                                 const FuncNode &node,
                                 std::vector<Proposal> &out) {
    if (!ctx.hw_model.caps.supports_cuda_max_registers ||
        ctx.tuning.grammar.gpu_max_registers_candidates.empty()) {
        return;
    }
    const FuncScheduleSpec *cur_spec = base_tree.find_func(node.name);
    int root_k_idx = node.topo_index;
    if (cur_spec != nullptr && cur_spec->placement != PlacementKind::ComputeRoot &&
        !cur_spec->compute_at_func.empty()) {
        if (const FuncNode *rn = ctx.dag.find_node(cur_spec->compute_at_func)) {
            root_k_idx = rn->topo_index;
        }
    }
    if (root_k_idx < 0 || root_k_idx >= static_cast<int>(base_tree.funcs.size()) ||
        base_tree.funcs[root_k_idx].placement != PlacementKind::ComputeRoot ||
        base_tree.funcs[root_k_idx].has_lock(ScheduleLock::Storage)) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    for (int cap : ctx.tuning.grammar.gpu_max_registers_candidates) {
        if (cap <= 0 || base_tree.funcs[root_k_idx].max_registers() == cap) {
            continue;
        }
        propose_target_directive_func(
            out, "TuneExecution:MaxRegisters", ctx.dag.nodes[root_k_idx],
            TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", cap}, prio,
            "capped CUDA registers per thread to " + std::to_string(cap) +
                " to raise SM occupancy");
    }
}

void propose_gather_scatter_storage_transpose(const FuncNode &node,
                                              const FuncScheduleSpec &orig,
                                              double prio,
                                              std::vector<Proposal> &out) {
    if (node.is_output || node.is_extern || node.is_structural_cut ||
        node.root_bounds.size() < 2 || orig.has_lock(ScheduleLock::Storage)) {
        return;
    }
    const std::string &d0 = node.root_bounds[0].var;
    const bool currently_planar = orig.storage_order.empty() || orig.storage_order[0] == d0;
    if (!currently_planar) {
        propose_storage_layout_func(
            out, "ReorderStorage:GatherScatterLayout", node, {}, "", 0,
            /*reset_storage_order=*/true, /*clear_alignment=*/true, prio,
            "restored planar storage order to improve contiguous gather/scatter access");
        return;
    }
    std::vector<std::string> order;
    if (node.root_bounds.size() >= 3) {
        order.push_back(node.root_bounds[2].var);
        order.push_back(node.root_bounds[0].var);
        order.push_back(node.root_bounds[1].var);
        for (size_t d = 3; d < node.root_bounds.size(); ++d) {
            order.push_back(node.root_bounds[d].var);
        }
    } else {
        order = {node.root_bounds[1].var, node.root_bounds[0].var};
    }
    const std::string align_dim = order[0];
    propose_storage_layout_func(
        out, "ReorderStorage:GatherScatterLayout", node, std::move(order), align_dim, 0,
        /*reset_storage_order=*/false, /*clear_alignment=*/false, prio,
        "transposed storage order to put " + align_dim +
            " innermost to reduce gather/scatter strides");
}

void propose_gather_scatter_inner_swap(const TacticContext &ctx,
                                       const ScheduleTree &base_tree,
                                       const FuncNode &node,
                                       const FuncScheduleSpec &orig,
                                       double prio,
                                       std::vector<Proposal> &out) {
    const StageScheduleSpec &st0 = orig.stages[0];
    if (orig.has_lock(ScheduleLock::Stages) || st0.stage_index != 0 || st0.reorder_vars.size() < 2) {
        return;
    }
    const std::string &v0 = st0.reorder_vars[0];
    const std::string &v1 = st0.reorder_vars[1];
    const LoopAnnotation a0 = get_loop_annotation(st0, v0);
    const LoopAnnotation a1 = get_loop_annotation(st0, v1);
    if (a0 == LoopAnnotation::Parallel || a1 == LoopAnnotation::Parallel ||
        a0 == LoopAnnotation::GPUBlock || a1 == LoopAnnotation::GPUBlock ||
        is_var_referenced_externally(base_tree, node.name, v0) ||
        is_var_referenced_externally(base_tree, node.name, v1)) {
        return;
    }

    StageScheduleSpec new_st = st0;
    std::swap(new_st.reorder_vars[0], new_st.reorder_vars[1]);
    if (a0 != LoopAnnotation::Vectorize) {
        propose_stage_loops_func(
            out, "ReorderStorage:GatherScatterLayout", node, std::move(new_st), prio,
            "swapped inner loops (" + v0 + ", " + v1 + ") to improve gather/scatter locality",
            ScheduleLock::Stages, /*clear_compute_with=*/true);
        return;
    }
    if (a1 != LoopAnnotation::Serial || orig.has_lock(ScheduleLock::SplitFactors)) {
        return;
    }
    for (SplitDirective &sp : new_st.splits) {
        if (sp.inner_var != v1 || sp.is_rvar) {
            continue;
        }
        sp.factor = (std::max)(sp.factor, natural_output_lanes(node, ctx.hw_model));
        set_loop_annotation(new_st, v0, LoopAnnotation::Serial);
        set_loop_annotation(new_st, v1, LoopAnnotation::Vectorize);
        propose_stage_loops_func(
            out, "ReorderStorage:GatherScatterLayout", node, std::move(new_st), prio,
            "swapped inner loops (" + v0 + ", " + v1 + ") and re-vectorized " + v1 +
                " to avoid gather/scatter SIMD penalty",
            ScheduleLock::Stages, /*clear_compute_with=*/true);
        return;
    }
}

void propose_gather_scatter_layout(const TacticContext &ctx,
                                   const ScheduleTree &base_tree,
                                   const FuncNode &node,
                                   const FuncProfileMetrics &metrics,
                                   std::vector<Proposal> &out) {
    if (metrics.gathers + metrics.scatters == 0) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty() ||
        node.stages.empty() || node.stages[0].pure_dims.size() < 2) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    propose_gather_scatter_storage_transpose(node, *orig, prio, out);
    propose_gather_scatter_inner_swap(ctx, base_tree, node, *orig, prio, out);
}

void propose_cross_cut_storage_order(const TacticContext &ctx,
                                     const ScheduleTree &base_tree,
                                     const FuncNode &node,
                                     std::vector<Proposal> &out) {
    if (node.is_output || node.is_extern || node.root_bounds.size() < 2 || node.consumers.empty()) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (!orig || orig->placement != PlacementKind::ComputeRoot || orig->has_lock(ScheduleLock::Storage)) {
        return;
    }
    const std::vector<std::string> p_args = get_pure_storage_args(node);
    if (p_args.size() < 2) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    for (const std::string &cname : node.consumers) {
        const FuncNode *cn = ctx.dag.find_node(cname);
        if (!cn || cn->preferred_reuse_lane_dim < 1 ||
            static_cast<size_t>(cn->preferred_reuse_lane_dim) >= p_args.size()) {
            continue;
        }
        const int target_dim = cn->preferred_reuse_lane_dim;
        std::vector<std::string> new_order;
        new_order.reserve(p_args.size());
        new_order.push_back(p_args[static_cast<size_t>(target_dim)]);
        for (size_t d = 0; d < p_args.size(); ++d) {
            if (static_cast<int>(d) != target_dim) {
                new_order.push_back(p_args[d]);
            }
        }
        if (orig->storage_order == new_order) {
            continue;
        }
        const std::string inner_dim = new_order[0];
        propose_storage_layout_func(
            out, "ReorderStorage:AlignStorage", node, std::move(new_order), inner_dim, 0,
            /*reset_storage_order=*/false, /*clear_alignment=*/false, prio,
            "reordered storage so consumer reuse dimension " + inner_dim + " is unit-stride");
        break;
    }
}

}  // namespace

void make_tune_execution_proposals(const TacticContext &ctx,
                                   const ScheduleTree &base_tree,
                                   std::vector<Proposal> &out) {
    if (ctx.wants_seed()) {
        propose_seed_max_registers(ctx, base_tree, out);
    }
    if (!ctx.wants_cegar()) {
        return;
    }
    propose_specialize_guards(ctx, base_tree, out);
    const std::vector<int> b_indices = resolve_cegar_bottlenecks(ctx);
    for (size_t bi = 0; bi < b_indices.size(); ++bi) {
        const int b_idx = b_indices[bi];
        if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
        propose_never_partition_and_prefetch(ctx, base_tree, node, out);
        if (bi == 0) {
            propose_cegar_max_registers(ctx, base_tree, node, out);
        }
    }
}

void make_reorder_storage_proposals(const TacticContext &ctx,
                                    const ScheduleTree &base_tree,
                                    std::vector<Proposal> &out) {
    for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
        if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
        const FuncProfileMetrics metrics = lookup_func_metrics(ctx, node.name);
        propose_gather_scatter_layout(ctx, base_tree, node, metrics, out);
        propose_cross_cut_storage_order(ctx, base_tree, node, out);
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
