#include "proposals/PlacementProposals.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "estimates/Estimates.h"
#include "proposals/Builders.h"
#include "schedule/Simulation.h"
#include "tactics/TacticSupport.h"
#include "util/Format.h"

#include <algorithm>
#include <iterator>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

std::vector<std::pair<int, int64_t>> rank_root_producers(const FuncGraphInfo &dag,
                                                         const ScheduleTree &tree) {
    std::vector<std::pair<int, int64_t>> root_prods;
    for (const FuncNode &node : dag.nodes) {
        if (node.is_output || is_extern_func(node)) {
            continue;
        }
        const FuncScheduleSpec *ps = tree.find_func(node.name);
        if (!ps || ps->placement != PlacementKind::ComputeRoot ||
            ps->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        if (any_stage(node, [](const StageAnalysis &sa) {
                return sa.algebra.scan.has_value() && sa.pure_dims.empty();
            })) {
            continue;
        }
        root_prods.emplace_back(node.topo_index,
                                (std::max)(int64_t{1}, node.estimated_root_bytes));
    }
    std::stable_sort(root_prods.begin(), root_prods.end(),
                     [](const auto &a, const auto &b) { return a.second > b.second; });
    return root_prods;
}

int single_group_host(const FuncGraphInfo &dag,
                      const ScheduleTree &tree,
                      const std::vector<int> &sink,
                      int p_idx) {
    const auto sites = collect_effective_read_sites(dag, tree, p_idx);
    int single_host = -1;
    for (const auto &[c_idx, _st] : sites) {
        if (c_idx < 0 || c_idx >= static_cast<int>(sink.size()) ||
            sink[static_cast<size_t>(c_idx)] < 0) {
            return -1;
        }
        const int h = sink[static_cast<size_t>(c_idx)];
        if (single_host < 0) {
            single_host = h;
        } else if (single_host != h) {
            return -1;
        }
    }
    return single_host;
}

void propose_gpu_shared_merge(const TacticContext &ctx,
                              const FuncNode &pnode,
                              const FuncNode &hnode,
                              const std::string &outer_var,
                              double saved_ns,
                              std::vector<Proposal> &out) {
    std::vector<int64_t> cbox(hnode.root_bounds.size(), 1);
    if (!cbox.empty()) {
        cbox[0] = std::min<int64_t>(ctx.tuning.tactics.shared_merge_block_x,
                                    hnode.root_bounds[0].extent_est);
    }
    if (cbox.size() >= 2) {
        cbox[1] = std::min<int64_t>(ctx.tuning.tactics.shared_merge_block_y,
                                    hnode.root_bounds[1].extent_est);
    }
    const std::vector<int64_t> pbox =
        compute_exact_producer_box_extents(ctx.dag, pnode, hnode, cbox);
    const uint64_t sh_bytes = compute_box_bytes(pnode, pbox);
    const uint64_t sh_cap = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    if (sh_bytes == 0 || sh_bytes > shared_merge_budget(sh_cap)) {
        return;
    }
    propose_compute_at_func(
        out, "PlaceFunc:GroupMerge", pnode, hnode.subgraph_id, hnode.name, outer_var,
        MemoryType::GPUShared, /*hoist_storage=*/false, -saved_ns,
        "staged " + format_bytes(static_cast<double>(sh_bytes)) +
            " block tile in GPUShared at " + hnode.name + "." + outer_var +
            " to fuse into consumer kernel",
        ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
    out.back().mutated_funcs = {pnode.name};
    out.back().flags |= ProposalFlags::RetileGpuShared;
    out.back().retile_box = pbox;
}

void propose_cpu_tile_merge(const TacticContext &ctx,
                            const FuncNode &pnode,
                            const FuncNode &hnode,
                            const std::string &outer_var,
                            const std::string &inner_var,
                            double saved_ns,
                            std::vector<Proposal> &out) {
    const std::string at_v = !inner_var.empty() ? inner_var : outer_var;
    propose_compute_at_func(
        out, "PlaceFunc:GroupMerge", pnode, hnode.subgraph_id, hnode.name, at_v,
        MemoryType::Auto, /*hoist_storage=*/!inner_var.empty(),
        -ctx.tuning.tactics.tile_savings_share * saved_ns,
        "fused per-tile into " + hnode.name + "." + at_v + " to eliminate root round-trip",
        ScheduleLock::Placement | ScheduleLock::Stages);
    out.back().mutated_funcs = {pnode.name};
    out.back().flags |= ProposalFlags::RetileAfterPlace;
    out.back().retile_depth = FusionDepth::OuterTileComputeAt;
}

void propose_cpu_sliding_merge(const TacticContext &ctx,
                               const ScheduleTree &base_tree,
                               const FuncNode &pnode,
                               const FuncNode &hnode,
                               const std::string &outer_var,
                               const std::string &inner_var,
                               double saved_ns,
                               std::vector<Proposal> &out) {
    const int64_t span_y = max_outgoing_stencil_span(ctx.dag, pnode, 1);
    const FuncScheduleSpec *hs = base_tree.find_func(hnode.name);
    if (inner_var.empty() || pnode.root_bounds.size() < 2 ||
        hnode.root_bounds.size() < 2 || hs == nullptr || hs->stages.empty() ||
        span_y < ctx.tuning.tactics.min_sliding_span_y ||
        span_y > ctx.tuning.tactics.max_sliding_span_y) {
        return;
    }
    const StageLoopMetadata hmd = compute_stage_loop_metadata(hnode, *hs, 0);
    auto root_it = hmd.origin_dim.find(inner_var);
    const auto inner_fp = compute_loop_footprint(hnode, ctx.trace, hs->stages[0], inner_var);
    bool can_slide_y =
        !hnode.has_boundary_clamp_select && inner_fp.has_value() &&
        root_it != hmd.origin_dim.end() && root_it->second == hnode.root_bounds[1].var;
    for (const EdgeFootprint &ef : hnode.incoming_edges) {
        if (ef.producer_name == pnode.name &&
            (ef.is_downsample || !ef.relation.supports_sliding_along(1))) {
            can_slide_y = false;
            break;
        }
    }
    if (!can_slide_y) {
        return;
    }
    const std::vector<int64_t> req_pbox =
        compute_exact_producer_box_extents(ctx.dag, pnode, hnode, inner_fp->pure_box);
    const int64_t min_fold =
        std::max<int64_t>(span_y, req_pbox.size() >= 2 ? req_pbox[1] : span_y) + 1;
    const int fold_f = compute_sliding_fold_factor(
        min_fold, pnode.root_bounds[1].extent_est, ctx.tuning.tactics.max_sliding_fold);
    if (fold_f == 0) {
        return;
    }
    propose_sliding_window_func(
        out, "PlaceFunc:GroupMerge", pnode, hnode.subgraph_id, hnode.name, outer_var,
        inner_var, pnode.root_bounds[1].var, fold_f, -saved_ns,
        "fused as " + std::to_string(fold_f) + "-row sliding window inside " +
            hnode.name + "." + inner_var + " to reuse stencil rows in cache",
        ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
    out.back().mutated_funcs = {pnode.name};
    out.back().flags |= ProposalFlags::RetileAfterPlace;
    out.back().retile_depth = FusionDepth::SlidingRing;
}

void propose_group_merge(const TacticContext &ctx,
                         const ScheduleTree &base_tree,
                         std::vector<Proposal> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const std::vector<int> sink = root_host_indices(ctx.dag, base_tree);

    int merge_prods_tried = 0;
    for (const auto &[p_idx, sink_bytes] : rank_root_producers(ctx.dag, base_tree)) {
        if (merge_prods_tried >= ctx.tuning.tactics.max_merge_producers) {
            break;
        }
        const FuncNode &pnode = ctx.dag.nodes[static_cast<size_t>(p_idx)];
        const double saved_ns = root_materialization_ns(ctx.hw_model, sink_bytes);

        if (total_node_alu_ops(pnode) <= ctx.tuning.grammar.max_inlined_ast_ops * 2) {
            propose_inline_func(
                out, "PlaceFunc:GroupMerge", pnode,
                -ctx.tuning.tactics.inline_savings_share * saved_ns,
                "inlined cheap producer into consumers to avoid " +
                    format_bytes(static_cast<double>(sink_bytes)) + " root buffer");
        }

        const int single_host = single_group_host(ctx.dag, base_tree, sink, p_idx);
        if (single_host < 0 || single_host == p_idx || !nothing_anchored_to(base_tree, pnode.name)) {
            continue;
        }
        if (any_stage(pnode, [](const StageAnalysis &sa) { return sa.algebra.scatter.has_value(); })) {
            continue;
        }

        const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(single_host)];
        std::string outer_var;
        std::string inner_var;
        if (!find_root_host_anchors(hnode, ctx.trace, base_tree, is_gpu, &outer_var, &inner_var)) {
            continue;
        }
        ++merge_prods_tried;

        if (is_gpu) {
            propose_gpu_shared_merge(ctx, pnode, hnode, outer_var, saved_ns, out);
        } else {
            propose_cpu_tile_merge(ctx, pnode, hnode, outer_var, inner_var, saved_ns, out);
            propose_cpu_sliding_merge(ctx, base_tree, pnode, hnode, outer_var, inner_var, saved_ns, out);
        }
    }
}

void propose_recompute_or_store(const TacticContext &ctx,
                                const ScheduleTree &base_tree,
                                std::vector<Proposal> &out) {
    for (const FuncNode &node : ctx.dag.nodes) {
        if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
            !node.prefer_inline) {
            continue;
        }
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->placement == PlacementKind::ComputeInline ||
            orig->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        propose_inline_func(
            out, "PlaceFunc:RecomputeOrStore", node, node.recompute_ns - node.materialize_ns,
            "inlined producer because recomputing is analytically cheaper than root materialization");
    }
}

void propose_bottleneck_inline(const TacticContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<Proposal> &out) {
    const GrammarConfig &gtune = ctx.tuning.grammar;
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
        if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (orig == nullptr || orig->placement == PlacementKind::ComputeInline ||
            orig->has_lock(ScheduleLock::Placement) || !can_inline_func(node) ||
            !nothing_anchored_to(base_tree, node.name)) {
            continue;
        }
        const int64_t alu = total_node_alu_ops(node);
        const int64_t stencil_area =
            (std::max<int64_t>)(1, max_outgoing_stencil_span(ctx.dag, node, 0) *
                                       max_outgoing_stencil_span(ctx.dag, node, 1));
        if (static_cast<int>(node.consumers.size()) > gtune.inline_max_fanout ||
            alu > gtune.max_inlined_ast_ops ||
            alu * stencil_area > gtune.max_inlined_ast_ops * 2) {
            continue;
        }
        propose_inline_func(
            out, "PlaceFunc:BottleneckInline", node, prio,
            "inlined profiled bottleneck producer into consumer(s) to eliminate buffer traffic",
            /*clear_compute_with=*/true);
    }
}

void try_hoist_storage_one_level(const ScheduleTree &base_tree,
                                 const FuncNode &node,
                                 const FuncScheduleSpec &orig,
                                 double prio,
                                 std::vector<Proposal> &out) {
    const FuncScheduleSpec *cons = base_tree.find_func(orig.compute_at_func);
    if (cons == nullptr || cons->stages.empty()) {
        return;
    }
    const auto &rvars = cons->stages[0].reorder_vars;
    auto it = std::find(rvars.begin(), rvars.end(), orig.compute_at_var);
    if (it == rvars.end() || (it + 1) == rvars.end()) {
        return;
    }
    const std::string outer_store_var = *(it + 1);
    if (is_fused_source_var(cons->stages[0], outer_store_var) ||
        outer_store_var == orig.compute_at_var) {
        return;
    }
    propose_sliding_window_func(
        out, "PlaceFunc:OutwardHoist", node, node.subgraph_id,
        orig.compute_at_func, outer_store_var, orig.compute_at_var, "", 0, prio,
        "hoisted storage to " + orig.compute_at_func + "." + outer_store_var +
            " (StoreAtComputeAt) to cut redundant recomputation",
        ScheduleLock::Placement | ScheduleLock::Storage, /*clear_compute_with=*/true);
}

void try_hoist_to_compute_root(const TacticContext &ctx,
                               const ScheduleTree &base_tree,
                               const FuncNode &node,
                               const FuncScheduleSpec &orig,
                               double prio,
                               std::vector<Proposal> &out) {
    if (ctx.baseline_tree == nullptr) {
        return;
    }
    const FuncScheduleSpec *root_tmpl = ctx.baseline_tree->find_func(node.name);
    if (root_tmpl == nullptr) {
        return;
    }
    std::set<std::string> mutated = {node.name};
    if (!orig.compute_at_func.empty()) {
        mutated.insert(orig.compute_at_func);
    }
    if (!has_upstream_attached_producers(base_tree, node.name) &&
        !orig.has_lock(ScheduleLock::Storage) && !orig.has_lock(ScheduleLock::Stages)) {
        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            const uint32_t saved_lock = fs->lock_mask;
            *fs = *root_tmpl;
            fs->lock_mask = saved_lock;
            add_synthesized_proposal(
                out, "PlaceFunc:OutwardHoist", node.name, std::move(cand),
                node.subgraph_id, std::move(mutated), prio,
                "hoisted over-recomputed producer to ComputeRoot",
                ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
        }
    } else if (!ctx.hw_model.caps.is_gpu && !orig.stages.empty()) {
        propose_root_keep_loops_func(
            out, "PlaceFunc:OutwardHoist", node, std::move(mutated),
            /*parallelize_outermost=*/true, prio,
            "hoisted over-recomputed producer to ComputeRoot while preserving nested producers",
            /*clear_compute_with=*/true);
    }
}

void propose_outward_hoist(const TacticContext &ctx,
                           const ScheduleTree &base_tree,
                           std::vector<Proposal> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const SearchConfig &stune = ctx.tuning.search;
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
        if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (orig == nullptr || node.is_output || node.is_extern ||
            orig->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        const FuncProfileMetrics metrics = lookup_func_metrics(ctx, node.name);
        if (metrics.points_required_at_root == 0 ||
            !(static_cast<double>(metrics.points_computed) >
              stune.cegar_recompute_ratio * static_cast<double>(metrics.points_required_at_root))) {
            continue;
        }
        if (orig->placement == PlacementKind::ComputeAt &&
            !orig->compute_at_func.empty() && !orig->compute_at_var.empty() && !is_gpu) {
            try_hoist_storage_one_level(base_tree, node, *orig, prio, out);
        }
        if (orig->placement != PlacementKind::ComputeRoot) {
            try_hoist_to_compute_root(ctx, base_tree, node, *orig, prio, out);
        }
    }
}

bool fits_cpu_stack_at_loop(const TacticContext &ctx,
                            const FuncNode &node,
                            const std::string &comp_fn,
                            const StageScheduleSpec &cst,
                            const std::string &loop_var) {
    const FuncNode *cnode = ctx.dag.find_node(comp_fn);
    if (!cnode) {
        return false;
    }
    const auto dfp = compute_loop_footprint(*cnode, ctx.trace, cst, loop_var);
    if (!dfp.has_value()) {
        return false;
    }
    const std::vector<int64_t> dbox =
        compute_exact_producer_box_extents(ctx.dag, node, *cnode, dfp->pure_box);
    const uint64_t dbytes = compute_box_bytes(node, dbox);
    return dbytes > 0 && dbytes <= tier_budget_bytes(ctx, MemoryTierId::CPUStack);
}

std::string find_deeper_legal_loop(const StageScheduleSpec &cst,
                                   const std::string &cur_var,
                                   bool is_gpu) {
    const auto &rvars = cst.reorder_vars;
    auto it = std::find(rvars.begin(), rvars.end(), cur_var);
    if (it == rvars.end() || it == rvars.begin()) {
        return {};
    }
    for (auto cand_it = it - 1;; --cand_it) {
        const std::string &var = *cand_it;
        const LoopAnnotation ann = get_loop_annotation(cst, var);
        const bool legal_cpu = (ann != LoopAnnotation::Vectorize && ann != LoopAnnotation::GPULane);
        const bool legal_gpu =
            !is_gpu || (ann != LoopAnnotation::GPUThread && ann != LoopAnnotation::GPULane);
        if (legal_cpu && legal_gpu && !is_fused_source_var(cst, var)) {
            return var;
        }
        if (cand_it == rvars.begin()) {
            break;
        }
    }
    return {};
}

void try_push_attached_inward(const TacticContext &ctx,
                              const ScheduleTree &base_tree,
                              const FuncNode &node,
                              const FuncScheduleSpec &orig,
                              double prio,
                              std::vector<Proposal> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const FuncScheduleSpec *cons = base_tree.find_func(orig.compute_at_func);
    if (cons == nullptr) {
        return;
    }
    const std::string &comp_fn = orig.compute_at_func;
    for (const StageScheduleSpec &cst : cons->stages) {
        const std::string deeper_var = find_deeper_legal_loop(cst, orig.compute_at_var, is_gpu);
        if (deeper_var.empty()) {
            continue;
        }
        const std::string rationale = "pushed compute_at inward to " + comp_fn + "." + deeper_var +
                                      " to shrink working set with low recompute growth";
        const bool keep_sliding =
            (orig.placement == PlacementKind::StoreAtComputeAt &&
             !orig.store_at_func.empty() && !orig.store_at_var.empty() &&
             orig.store_at_var != deeper_var);
        if (keep_sliding) {
            const std::string fold_d = orig.fold_storage ? orig.fold_storage->dim_var : std::string{};
            const int fold_f = orig.fold_storage ? orig.fold_storage->factor : 0;
            propose_sliding_window_func(
                out, "PlaceFunc:InwardFusion", node, node.subgraph_id, comp_fn,
                orig.store_at_var, deeper_var, fold_d, fold_f, prio, rationale,
                ScheduleLock::Placement, /*clear_compute_with=*/true);
            return;
        }
        MemoryType target_mem = orig.memory_type;
        bool target_hoist = orig.hoist_storage;
        if (!is_gpu && target_mem != MemoryType::Stack && target_mem != MemoryType::Register &&
            fits_cpu_stack_at_loop(ctx, node, comp_fn, cst, deeper_var)) {
            target_mem = MemoryType::Stack;
            target_hoist = false;
        }
        propose_compute_at_func(
            out, "PlaceFunc:InwardFusion", node, node.subgraph_id, comp_fn,
            deeper_var, target_mem, target_hoist, prio, rationale,
            ScheduleLock::Placement, /*clear_compute_with=*/true);
        return;
    }
}

void try_fuse_root_into_single_consumer(const TacticContext &ctx,
                                        const ScheduleTree &base_tree,
                                        const FuncNode &node,
                                        const FuncScheduleSpec &orig,
                                        double prio,
                                        std::vector<Proposal> &out) {
    const std::string cons_name = node.consumers[0];
    const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
    if (cons == nullptr || cons->placement == PlacementKind::ComputeInline ||
        cons->stages.empty() || cons->stages[0].reorder_vars.size() < 2) {
        return;
    }
    const std::string outer_var = cons->stages[0].reorder_vars.back();
    const LoopAnnotation ann = get_loop_annotation(cons->stages[0], outer_var);
    if (ann == LoopAnnotation::Vectorize || is_fused_source_var(cons->stages[0], outer_var)) {
        return;
    }
    ScheduleTree cand = base_tree;
    clear_compute_with_links(cand, node.name);
    if (!place_compute_at(cand, ctx.dag, node.topo_index, cons_name, outer_var,
                          orig.memory_type, /*hoist_storage=*/true)) {
        return;
    }
    if (ann == LoopAnnotation::Parallel && !orig.has_lock(ScheduleLock::Stages)) {
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            for (StageScheduleSpec &st : fs->stages) {
                for (LoopBinding &lb : st.bindings) {
                    if (lb.annotation == LoopAnnotation::Parallel) {
                        lb.annotation = LoopAnnotation::Serial;
                    }
                }
            }
        }
    }
    add_synthesized_proposal(
        out, "PlaceFunc:InwardFusion", node.name, std::move(cand),
        node.subgraph_id, {node.name, cons_name}, prio,
        "fused single-consumer root Func into " + cons_name + "." + outer_var +
            " to avoid full-buffer round-trip",
        ScheduleLock::Placement);
}

void propose_inward_fusion(const TacticContext &ctx,
                           const ScheduleTree &base_tree,
                           std::vector<Proposal> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const SearchConfig &stune = ctx.tuning.search;
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
        if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (orig == nullptr || node.is_output || node.is_extern ||
            orig->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        const FuncProfileMetrics metrics = lookup_func_metrics(ctx, node.name);
        const uint64_t prod_req = (std::max)(uint64_t{1}, metrics.points_required_at_production);
        if (metrics.points_required_inwards == 0 ||
            !(static_cast<double>(metrics.points_required_inwards) <=
              stune.cegar_inward_max_growth * static_cast<double>(prod_req))) {
            continue;
        }
        if ((orig->placement == PlacementKind::ComputeAt ||
             orig->placement == PlacementKind::StoreAtComputeAt) &&
            !orig->compute_at_func.empty() && !orig->compute_at_var.empty()) {
            try_push_attached_inward(ctx, base_tree, node, *orig, prio, out);
        } else if (orig->placement == PlacementKind::ComputeRoot &&
                   !is_hard_semantic_cut_node(node) && node.consumers.size() == 1 && !is_gpu) {
            try_fuse_root_into_single_consumer(ctx, base_tree, node, *orig, prio, out);
        }
    }
}

void emit_lca_steps_on_stage(const TacticContext &ctx,
                             const FuncNode &node,
                             const FuncScheduleSpec &orig,
                             const StageScheduleSpec &cst,
                             int cur_pos,
                             std::vector<Proposal> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const double prio = ttune.local_rewrite_priority;
    const std::string &comp_fn = orig.compute_at_func;
    const auto &rvars = cst.reorder_vars;

    int outward_added = 0;
    for (int k = cur_pos + 1;
         k < static_cast<int>(rvars.size()) && outward_added < ttune.max_lca_outward_steps; ++k) {
        const std::string &outer_v = rvars[static_cast<size_t>(k)];
        const LoopAnnotation ann = get_loop_annotation(cst, outer_v);
        if (is_fused_source_var(cst, outer_v) ||
            ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane) {
            continue;
        }
        if (is_gpu && ann == LoopAnnotation::GPUBlock) {
            const bool has_inner_block = std::any_of(
                rvars.begin(), rvars.begin() + k, [&](const std::string &v) {
                    return get_loop_annotation(cst, v) == LoopAnnotation::GPUBlock;
                });
            if (has_inner_block) {
                continue;
            }
        }
        propose_compute_at_func(
            out, "PlaceFunc:LcaLadderStep", node, node.subgraph_id, comp_fn, outer_v,
            is_gpu ? MemoryType::GPUShared : MemoryType::Auto, /*hoist_storage=*/!is_gpu, prio,
            "stepped compute_at outward along host ladder to " + comp_fn + "." + outer_v,
            ScheduleLock::Placement, /*clear_compute_with=*/true, /*clear_bound_extents=*/true);
        ++outward_added;
    }

    int inward_added = 0;
    for (int k = cur_pos - 1; k >= 0 && inward_added < ttune.max_lca_inward_steps; --k) {
        const std::string &inner_v = rvars[static_cast<size_t>(k)];
        const LoopAnnotation ann = get_loop_annotation(cst, inner_v);
        if (is_fused_source_var(cst, inner_v) ||
            ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane ||
            ann == LoopAnnotation::Unroll) {
            continue;
        }
        if (is_gpu && ann == LoopAnnotation::GPUThread &&
            (orig.memory_type == MemoryType::Register || node.stages.size() >= 2)) {
            continue;
        }
        MemoryType target_mem = orig.memory_type;
        if ((is_gpu && ann == LoopAnnotation::GPUThread) ||
            orig.memory_type == MemoryType::Stack || orig.memory_type == MemoryType::Register) {
            target_mem = MemoryType::Auto;
        }
        propose_compute_at_func(
            out, "PlaceFunc:LcaLadderStep", node, node.subgraph_id, comp_fn, inner_v,
            target_mem, orig.hoist_storage, prio,
            "stepped compute_at inward along host ladder to " + comp_fn + "." + inner_v,
            ScheduleLock::Placement, /*clear_compute_with=*/true, /*clear_bound_extents=*/true);
        ++inward_added;
    }
}

void propose_lca_ladder_step(const TacticContext &ctx,
                             const ScheduleTree &base_tree,
                             std::vector<Proposal> &out) {
    for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
        if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (orig == nullptr || is_cegar_hard_cut(node) || orig->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        if ((orig->placement != PlacementKind::ComputeAt &&
             orig->placement != PlacementKind::StoreAtComputeAt) ||
            orig->compute_at_func.empty() || orig->compute_at_var.empty()) {
            continue;
        }
        const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
        if (cons == nullptr) {
            continue;
        }
        for (const StageScheduleSpec &cst : cons->stages) {
            auto it = std::find(cst.reorder_vars.begin(), cst.reorder_vars.end(), orig->compute_at_var);
            if (it != cst.reorder_vars.end()) {
                const int cur_pos = static_cast<int>(std::distance(cst.reorder_vars.begin(), it));
                emit_lca_steps_on_stage(ctx, node, *orig, cst, cur_pos, out);
                break;
            }
        }
    }
}

int find_sole_effective_consumer(const FuncGraphInfo &dag,
                                 const ScheduleTree &base_tree,
                                 int producer_idx) {
    const auto sites = collect_effective_read_sites(dag, base_tree, producer_idx);
    if (sites.empty()) {
        return -1;
    }
    const int first = sites[0].first;
    for (const auto &[c_idx, _] : sites) {
        if (c_idx != first) {
            return -1;
        }
    }
    return first;
}

void propose_root_parallel_fuse(const TacticContext &ctx,
                                const ScheduleTree &base_tree,
                                std::vector<Proposal> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
        if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (orig == nullptr || is_cegar_hard_cut(node) || orig->placement != PlacementKind::ComputeRoot ||
            orig->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        const int cons_idx = find_sole_effective_consumer(ctx.dag, base_tree, node.topo_index);
        if (cons_idx < 0) {
            continue;
        }
        const std::string &cons_name = ctx.dag.nodes[cons_idx].name;
        const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
        if (cons == nullptr || cons->placement == PlacementKind::ComputeInline || cons->stages.empty()) {
            continue;
        }
        const auto &rvars = cons->stages[0].reorder_vars;
        std::string cand_v;
        if (is_gpu) {
            for (const std::string &v : rvars) {
                if (get_loop_annotation(cons->stages[0], v) == LoopAnnotation::GPUBlock) {
                    cand_v = v;
                    break;
                }
            }
        } else {
            for (int k = static_cast<int>(rvars.size()) - 1; k >= 0; --k) {
                if (get_loop_annotation(cons->stages[0], rvars[static_cast<size_t>(k)]) == LoopAnnotation::Parallel) {
                    cand_v = rvars[static_cast<size_t>(k)];
                    break;
                }
            }
        }
        if (!cand_v.empty()) {
            propose_compute_at_func(
                out, "PlaceFunc:RootParallelFuse", node, node.subgraph_id, cons_name, cand_v,
                is_gpu ? MemoryType::GPUShared : MemoryType::Auto, /*hoist_storage=*/!is_gpu, prio,
                "fused root Func at " + cons_name + "." + cand_v +
                    (is_gpu ? " in GPUShared" : " per parallel strip"),
                ScheduleLock::Placement, /*clear_compute_with=*/true);
        }
    }
}

}  // namespace

void make_place_func_proposals(const TacticContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<Proposal> &out) {
    const bool want_seed = ctx.wants_seed();
    const bool want_cegar = ctx.wants_cegar();
    if (want_seed) {
        propose_group_merge(ctx, base_tree, out);
    }
    if (want_seed && want_cegar) {
        propose_recompute_or_store(ctx, base_tree, out);
    }
    if (want_cegar) {
        propose_bottleneck_inline(ctx, base_tree, out);
        propose_outward_hoist(ctx, base_tree, out);
        propose_inward_fusion(ctx, base_tree, out);
        propose_lca_ladder_step(ctx, base_tree, out);
        propose_root_parallel_fuse(ctx, base_tree, out);
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
