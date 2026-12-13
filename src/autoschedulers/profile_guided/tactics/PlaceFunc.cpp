#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "schedule/State.h"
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

uint64_t shared_merge_budget(uint64_t shared_bytes) {
    return (shared_bytes * 2) / 3;
}

std::vector<std::pair<int, int64_t>> rank_root_producers(const FuncGraphInfo &dag, const ScheduleTree &tree) {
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
        if (c_idx < 0 || c_idx >= static_cast<int>(sink.size()) || sink[static_cast<size_t>(c_idx)] < 0) {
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

double root_materialization_ns(const HardwareModel &hw_model, int64_t bytes) {
    return static_cast<double>(bytes) *
               (2.0 / std::max(1.0, hw_model.costs.dram_bw_bytes_per_ns) + hw_model.costs.alloc_ns_per_byte) +
           hw_model.costs.launch_or_barrier_ns;
}

void propose_gpu_shared_merge(const TacticalContext &ctx,
                              const ScheduleTree &base_tree,
                              const FuncNode &pnode,
                              const FuncNode &hnode,
                              const std::string &outer_var,
                              double saved_ns,
                              std::vector<ScheduleMove> &out) {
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
    if (sh_bytes > 0 && sh_bytes <= shared_merge_budget(sh_cap)) {
        ScheduleTree sh_cand = base_tree;
        if (attach_compute_at(sh_cand, ctx.dag, pnode.topo_index, hnode.name, outer_var,
                              MemoryType::GPUShared, /*hoist=*/false)) {
            retile_attached_gpu_shared(sh_cand.funcs[static_cast<size_t>(pnode.topo_index)],
                                       pnode, ctx, pbox, base_tree.find_func(hnode.name));
            emit_move(out, "PlaceFunc:GroupMerge", pnode.name, std::move(sh_cand), hnode.subgraph_id,
                      {pnode.name}, -saved_ns,
                      "staged " + format_bytes(static_cast<double>(sh_bytes)) +
                          " block tile in GPUShared at " + hnode.name + "." + outer_var +
                          " to fuse into consumer kernel",
                      ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
        }
    }
}

void propose_cpu_tile_merge(const TacticalContext &ctx,
                            const ScheduleTree &base_tree,
                            const FuncNode &pnode,
                            const FuncNode &hnode,
                            const std::string &outer_var,
                            const std::string &inner_var,
                            double saved_ns,
                            std::vector<ScheduleMove> &out) {
    ScheduleTree tile_cand = base_tree;
    const std::string &at_v = !inner_var.empty() ? inner_var : outer_var;
    if (attach_compute_at(tile_cand, ctx.dag, pnode.topo_index, hnode.name, at_v,
                          MemoryType::Auto, /*hoist=*/!inner_var.empty())) {
        retile_attached(tile_cand.funcs[static_cast<size_t>(pnode.topo_index)], pnode, ctx,
                        DominanceLatticeLevel::OuterTileComputeAt);
        emit_move(out, "PlaceFunc:GroupMerge", pnode.name, std::move(tile_cand), hnode.subgraph_id,
                  {pnode.name}, -ctx.tuning.tactics.tile_savings_share * saved_ns,
                  "fused per-tile into " + hnode.name + "." + at_v + " to eliminate root round-trip",
                  ScheduleLock::Placement | ScheduleLock::Stages);
    }
}

void propose_cpu_sliding_merge(const TacticalContext &ctx,
                               const ScheduleTree &base_tree,
                               const FuncNode &pnode,
                               const FuncNode &hnode,
                               const std::string &outer_var,
                               const std::string &inner_var,
                               double saved_ns,
                               std::vector<ScheduleMove> &out) {
    const int64_t span_y = max_outgoing_stencil_span(ctx.dag, pnode, 1);
    const FuncScheduleSpec *hs = base_tree.find_func(hnode.name);
    if (!inner_var.empty() && pnode.root_bounds.size() >= 2 &&
        hnode.root_bounds.size() >= 2 && hs != nullptr && !hs->stages.empty() &&
        span_y >= ctx.tuning.tactics.min_sliding_span_y &&
        span_y <= ctx.tuning.tactics.max_sliding_span_y) {
        const StageLoopMetadata hmd = compute_stage_loop_metadata(hnode, *hs, 0);
        auto root_it = hmd.origin_dim.find(inner_var);
        const auto inner_fp =
            compute_loop_footprint(hnode, ctx.trace, hs->stages[0], inner_var);
        bool can_slide_y =
            !hnode.has_boundary_clamp_select &&
            inner_fp.has_value() &&
            root_it != hmd.origin_dim.end() &&
            root_it->second == hnode.root_bounds[1].var;
        for (const EdgeFootprint &ef : hnode.incoming_edges) {
            if (ef.producer_name == pnode.name &&
                (ef.is_downsample || !ef.relation.supports_sliding_along(1))) {
                can_slide_y = false;
                break;
            }
        }
        if (can_slide_y) {
            const std::vector<int64_t> req_pbox =
                compute_exact_producer_box_extents(ctx.dag, pnode, hnode, inner_fp->pure_box);
            const int64_t min_fold =
                std::max<int64_t>(span_y, req_pbox.size() >= 2 ? req_pbox[1] : span_y) + 1;
            int fold_f = 2;
            while (fold_f < min_fold && fold_f < ctx.tuning.tactics.max_sliding_fold) {
                fold_f *= 2;
            }
            if (fold_f >= min_fold &&
                pnode.root_bounds[1].extent_est > fold_f * 2) {
                ScheduleTree slide_cand = base_tree;
                if (attach_sliding_ring(slide_cand, ctx.dag, pnode.topo_index, hnode.name, outer_var,
                                        inner_var, pnode.root_bounds[1].var, fold_f)) {
                    retile_attached(slide_cand.funcs[static_cast<size_t>(pnode.topo_index)], pnode, ctx,
                                    DominanceLatticeLevel::SlidingRing);
                    emit_move(out, "PlaceFunc:GroupMerge", pnode.name, std::move(slide_cand), hnode.subgraph_id,
                              {pnode.name}, -saved_ns,
                              "fused as " + std::to_string(fold_f) + "-row sliding window inside " +
                                  hnode.name + "." + inner_var + " to reuse stencil rows in cache",
                              ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
                }
            }
        }
    }
}

void propose_group_merge(const TacticalContext &ctx,
                         const ScheduleTree &base_tree,
                         std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const std::vector<int> sink = resolve_group_sinks(ctx.dag, base_tree);

    int merge_prods_tried = 0;
    for (const auto &[p_idx, sink_bytes] : rank_root_producers(ctx.dag, base_tree)) {
        if (merge_prods_tried >= ctx.tuning.tactics.max_merge_producers) {
            break;
        }
        const FuncNode &pnode = ctx.dag.nodes[static_cast<size_t>(p_idx)];
        const double saved_ns = root_materialization_ns(ctx.hw_model, sink_bytes);

        if (total_node_alu_ops(pnode) <= ctx.tuning.grammar.max_inlined_ast_ops * 2) {
            ScheduleTree inl = base_tree;
            if (inline_func(inl, ctx.dag, p_idx)) {
                emit_move(out, "PlaceFunc:GroupMerge", pnode.name, std::move(inl), pnode.subgraph_id,
                          {pnode.name}, -ctx.tuning.tactics.inline_savings_share * saved_ns,
                          "inlined cheap producer into consumers to avoid " +
                              format_bytes(static_cast<double>(sink_bytes)) + " root buffer",
                          ScheduleLock::Placement | ScheduleLock::Stages);
            }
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
            propose_gpu_shared_merge(ctx, base_tree, pnode, hnode, outer_var, saved_ns, out);
        } else {
            propose_cpu_tile_merge(ctx, base_tree, pnode, hnode, outer_var, inner_var, saved_ns, out);
            propose_cpu_sliding_merge(ctx, base_tree, pnode, hnode, outer_var, inner_var, saved_ns, out);
        }
    }
}

void propose_recompute_or_store(const TacticalContext &ctx,
                                const ScheduleTree &base_tree,
                                std::vector<ScheduleMove> &out) {
    for (const FuncNode &node : ctx.dag.nodes) {
        if (!node.prefer_inline) {
            continue;
        }
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->placement == PlacementKind::ComputeInline ||
            orig->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        ScheduleTree cand = base_tree;
        if (inline_func(cand, ctx.dag, node.topo_index)) {
            const double delta_ns = node.recompute_ns - node.materialize_ns;
            emit_move(out, "PlaceFunc:RecomputeOrStore", node.name, std::move(cand), node.subgraph_id,
                      {node.name}, delta_ns,
                      "inlined producer because recomputing is analytically cheaper than root materialization",
                      ScheduleLock::Placement | ScheduleLock::Stages);
        }
    }
}

bool is_cegar_hard_cut(const FuncNode &node) {
    return node.is_output || node.is_extern || node.pyramid_octave >= 1 ||
           node.cut_reason == CutReason::MultiscaleBoundary ||
           node.cut_reason == CutReason::HistogramScatter ||
           node.cut_reason == CutReason::SequentialRecurrence ||
           node.cut_reason == CutReason::DataDependentGather;
}

void propose_bottleneck_inline(const TacticalContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<ScheduleMove> &out) {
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
        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        if (inline_func(cand, ctx.dag, node.topo_index)) {
            emit_local_move(out, "PlaceFunc:BottleneckInline", node.name, std::move(cand),
                            node.subgraph_id, {node.name}, prio,
                            "inlined profiled bottleneck producer into consumer(s) to eliminate buffer traffic",
                            ScheduleLock::Placement | ScheduleLock::Stages);
        }
    }
}

void propose_outward_hoist(const TacticalContext &ctx,
                           const ScheduleTree &base_tree,
                           std::vector<ScheduleMove> &out) {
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
            const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
            if (cons != nullptr && !cons->stages.empty()) {
                const auto &rvars = cons->stages[0].reorder_vars;
                auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
                if (it != rvars.end() && (it + 1) != rvars.end()) {
                    const std::string outer_store_var = *(it + 1);
                    if (!is_fused_source_var(cons->stages[0], outer_store_var) &&
                        outer_store_var != orig->compute_at_var) {
                        ScheduleTree cand = base_tree;
                        clear_compute_with_links(cand, node.name);
                        if (attach_sliding_ring(cand, ctx.dag, node.topo_index, orig->compute_at_func,
                                                outer_store_var, orig->compute_at_var, "", 0)) {
                            emit_local_move(out, "PlaceFunc:OutwardHoist", node.name, std::move(cand),
                                            node.subgraph_id, {node.name, orig->compute_at_func}, prio,
                                            "hoisted storage to " + orig->compute_at_func + "." +
                                                outer_store_var + " (StoreAtComputeAt) to cut redundant recomputation",
                                            ScheduleLock::Placement | ScheduleLock::Storage);
                        }
                    }
                }
            }
        }

        if (orig->placement != PlacementKind::ComputeRoot && ctx.baseline_tree != nullptr) {
            if (const FuncScheduleSpec *root_tmpl = ctx.baseline_tree->find_func(node.name)) {
                ScheduleTree cand = base_tree;
                clear_compute_with_links(cand, node.name);
                std::set<std::string> mutated = {node.name};
                if (!orig->compute_at_func.empty()) {
                    mutated.insert(orig->compute_at_func);
                }
                if (!has_upstream_attached_producers(cand, node.name) &&
                    !orig->has_lock(ScheduleLock::Storage) && !orig->has_lock(ScheduleLock::Stages)) {
                    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                        const uint32_t saved_lock = fs->lock_mask;
                        *fs = *root_tmpl;
                        fs->lock_mask = saved_lock;
                        emit_local_move(out, "PlaceFunc:OutwardHoist", node.name, std::move(cand),
                                        node.subgraph_id, std::move(mutated), prio,
                                        "hoisted over-recomputed producer to ComputeRoot",
                                        ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
                    }
                } else if (!is_gpu && !orig->stages.empty()) {
                    if (hoist_to_root_preserving_stages(cand, ctx.dag, node.topo_index,
                                                        /*parallelize_outermost=*/true)) {
                        emit_local_move(out, "PlaceFunc:OutwardHoist", node.name, std::move(cand),
                                        node.subgraph_id, std::move(mutated), prio,
                                        "hoisted over-recomputed producer to ComputeRoot while preserving nested producers",
                                        ScheduleLock::Placement);
                    }
                }
            }
        }
    }
}

void propose_inward_fusion(const TacticalContext &ctx,
                           const ScheduleTree &base_tree,
                           std::vector<ScheduleMove> &out) {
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
            if (const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func)) {
                bool pushed_inward = false;
                for (const StageScheduleSpec &cst : cons->stages) {
                    const auto &rvars = cst.reorder_vars;
                    auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
                    if (it == rvars.end() || it == rvars.begin()) {
                        continue;
                    }
                    for (auto cand_it = it - 1;; --cand_it) {
                        const std::string &deeper_var = *cand_it;
                        const LoopAnnotation ann = get_loop_annotation(cst, deeper_var);
                        const bool legal_cpu =
                            (ann != LoopAnnotation::Vectorize && ann != LoopAnnotation::GPULane);
                        const bool legal_gpu =
                            !is_gpu || (ann != LoopAnnotation::GPUThread && ann != LoopAnnotation::GPULane);
                        if (legal_cpu && legal_gpu && !is_fused_source_var(cst, deeper_var)) {
                            ScheduleTree cand = base_tree;
                            clear_compute_with_links(cand, node.name);
                            bool applied = false;
                            if (orig->placement == PlacementKind::StoreAtComputeAt &&
                                !orig->store_at_func.empty() && !orig->store_at_var.empty() &&
                                orig->store_at_var != deeper_var) {
                                const std::string fold_d =
                                    orig->fold_storage ? orig->fold_storage->dim_var : std::string{};
                                const int fold_f = orig->fold_storage ? orig->fold_storage->factor : 0;
                                applied = attach_sliding_ring(cand, ctx.dag, node.topo_index,
                                                              orig->compute_at_func, orig->store_at_var,
                                                              deeper_var, fold_d, fold_f);
                            } else {
                                MemoryType target_mem = orig->memory_type;
                                bool target_hoist = orig->hoist_storage;
                                if (!is_gpu && target_mem != MemoryType::Stack &&
                                    target_mem != MemoryType::Register) {
                                    if (const FuncNode *cnode = ctx.dag.find_node(orig->compute_at_func)) {
                                        if (const auto dfp = compute_loop_footprint(*cnode, ctx.trace, cst, deeper_var)) {
                                            const std::vector<int64_t> dbox =
                                                compute_exact_producer_box_extents(ctx.dag, node, *cnode, dfp->pure_box);
                                            const uint64_t dbytes = compute_box_bytes(node, dbox);
                                            if (dbytes > 0 && dbytes <= tier_budget_bytes(ctx, MemoryTierId::CPUStack)) {
                                                target_mem = MemoryType::Stack;
                                                target_hoist = false;
                                            }
                                        }
                                    }
                                }
                                applied = attach_compute_at(cand, ctx.dag, node.topo_index,
                                                            orig->compute_at_func, deeper_var,
                                                            target_mem, target_hoist);
                            }
                            if (applied) {
                                emit_local_move(out, "PlaceFunc:InwardFusion", node.name, std::move(cand),
                                                node.subgraph_id, {node.name, orig->compute_at_func}, prio,
                                                "pushed compute_at inward to " + orig->compute_at_func + "." +
                                                    deeper_var + " to shrink working set with low recompute growth",
                                                ScheduleLock::Placement);
                                pushed_inward = true;
                            }
                            break;
                        }
                        if (cand_it == rvars.begin()) {
                            break;
                        }
                    }
                    if (pushed_inward) {
                        break;
                    }
                }
            }
        } else if (orig->placement == PlacementKind::ComputeRoot &&
                   !is_hard_semantic_cut_node(node) && node.consumers.size() == 1 && !is_gpu) {
            const std::string &cons_name = node.consumers[0];
            const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
            if (cons != nullptr && cons->placement != PlacementKind::ComputeInline &&
                !cons->stages.empty() && cons->stages[0].reorder_vars.size() >= 2) {
                const std::string &outer_var = cons->stages[0].reorder_vars.back();
                const LoopAnnotation ann = get_loop_annotation(cons->stages[0], outer_var);
                if (ann != LoopAnnotation::Vectorize && !is_fused_source_var(cons->stages[0], outer_var)) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    if (attach_compute_at(cand, ctx.dag, node.topo_index, cons_name, outer_var,
                                          orig->memory_type, /*hoist_storage=*/true)) {
                        if (ann == LoopAnnotation::Parallel && !orig->has_lock(ScheduleLock::Stages)) {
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
                        emit_local_move(out, "PlaceFunc:InwardFusion", node.name, std::move(cand),
                                        node.subgraph_id, {node.name, cons_name}, prio,
                                        "fused single-consumer root Func into " + cons_name + "." + outer_var +
                                            " to avoid full-buffer round-trip",
                                        ScheduleLock::Placement);
                    }
                }
            }
        }
    }
}

void propose_lca_ladder_step(const TacticalContext &ctx,
                             const ScheduleTree &base_tree,
                             std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const double prio = ttune.local_rewrite_priority;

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
            const auto &rvars = cst.reorder_vars;
            auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
            if (it == rvars.end()) {
                continue;
            }
            const int cur_pos = static_cast<int>(std::distance(rvars.begin(), it));

            int outward_added = 0;
            for (int k = cur_pos + 1;
                 k < static_cast<int>(rvars.size()) && outward_added < ttune.max_lca_outward_steps; ++k) {
                const std::string &outer_v = rvars[static_cast<size_t>(k)];
                if (is_fused_source_var(cst, outer_v)) {
                    continue;
                }
                const LoopAnnotation ann = get_loop_annotation(cst, outer_v);
                if (ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane) {
                    continue;
                }
                if (is_gpu && ann == LoopAnnotation::GPUBlock) {
                    bool has_inner_gpu_block = false;
                    for (int bk = 0; bk < k; ++bk) {
                        if (get_loop_annotation(cst, rvars[static_cast<size_t>(bk)]) ==
                            LoopAnnotation::GPUBlock) {
                            has_inner_gpu_block = true;
                            break;
                        }
                    }
                    if (has_inner_gpu_block) {
                        continue;
                    }
                }
                ScheduleTree cand = base_tree;
                clear_compute_with_links(cand, node.name);
                const MemoryType mem = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
                if (attach_compute_at(cand, ctx.dag, node.topo_index, orig->compute_at_func, outer_v,
                                      mem, /*hoist_storage=*/!is_gpu)) {
                    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                        fs->bound_extents.clear();
                    }
                    emit_local_move(out, "PlaceFunc:LcaLadderStep", node.name, std::move(cand), node.subgraph_id,
                                    {node.name, orig->compute_at_func}, prio,
                                    "stepped compute_at outward along host ladder to " +
                                        orig->compute_at_func + "." + outer_v,
                                    ScheduleLock::Placement);
                    ++outward_added;
                }
            }

            int inward_added = 0;
            for (int k = cur_pos - 1; k >= 0 && inward_added < ttune.max_lca_inward_steps; --k) {
                const std::string &inner_v = rvars[static_cast<size_t>(k)];
                if (is_fused_source_var(cst, inner_v)) {
                    continue;
                }
                const LoopAnnotation ann = get_loop_annotation(cst, inner_v);
                if (ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane ||
                    ann == LoopAnnotation::Unroll) {
                    continue;
                }
                if (is_gpu && ann == LoopAnnotation::GPUThread &&
                    (orig->memory_type == MemoryType::Register || node.stages.size() >= 2)) {
                    continue;
                }
                ScheduleTree cand = base_tree;
                clear_compute_with_links(cand, node.name);
                MemoryType target_mem = orig->memory_type;
                if ((is_gpu && ann == LoopAnnotation::GPUThread) ||
                    orig->memory_type == MemoryType::Stack ||
                    orig->memory_type == MemoryType::Register) {
                    target_mem = MemoryType::Auto;
                }
                if (attach_compute_at(cand, ctx.dag, node.topo_index, orig->compute_at_func, inner_v,
                                      target_mem, orig->hoist_storage)) {
                    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                        fs->bound_extents.clear();
                    }
                    emit_local_move(out, "PlaceFunc:LcaLadderStep", node.name, std::move(cand), node.subgraph_id,
                                    {node.name, orig->compute_at_func}, prio,
                                    "stepped compute_at inward along host ladder to " +
                                        orig->compute_at_func + "." + inner_v,
                                    ScheduleLock::Placement);
                    ++inward_added;
                }
            }
            break;
        }
    }
}

void propose_root_parallel_fuse(const TacticalContext &ctx,
                                const ScheduleTree &base_tree,
                                std::vector<ScheduleMove> &out) {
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

        const auto sites = collect_effective_read_sites(ctx.dag, base_tree, node.topo_index);
        if (sites.empty()) {
            continue;
        }
        const int first_cons_idx = sites[0].first;
        bool single_consumer = true;
        for (const auto &[c_idx, _] : sites) {
            if (c_idx != first_cons_idx) {
                single_consumer = false;
                break;
            }
        }
        if (!single_consumer) {
            continue;
        }

        const std::string &cons_name = ctx.dag.nodes[first_cons_idx].name;
        const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
        if (cons == nullptr || cons->placement == PlacementKind::ComputeInline || cons->stages.empty()) {
            continue;
        }
        const auto &rvars = cons->stages[0].reorder_vars;
        std::string cand_v;
        if (is_gpu) {
            // Pick innermost `GPUBlock` loop so fused producers are never placed between block loops.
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
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            const MemoryType mem = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
            if (attach_compute_at(cand, ctx.dag, node.topo_index, cons_name, cand_v,
                                  mem, /*hoist_storage=*/!is_gpu)) {
                emit_local_move(out, "PlaceFunc:RootParallelFuse", node.name, std::move(cand),
                                node.subgraph_id, {node.name, cons_name}, prio,
                                "fused root Func at " + cons_name + "." + cand_v +
                                    (is_gpu ? " in GPUShared" : " per parallel strip"),
                                ScheduleLock::Placement);
            }
        }
    }
}

// Unified 1D placement-lattice navigator (`Inline <-> InnerLoop <-> StoreAt+ComputeAt <->
// OuterTile <-> ComputeRoot`) combining Phase 2/3 `GroupMerge`, analytical `RecomputeOrStore`,
// and Phase 4 CEGAR `OutwardHoist`, `InwardFusion`, `LcaLadderStep`, and `RootParallelFuse`.
class PlaceFuncTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "PlaceFunc";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase |
               TacticTrigger::MemoryBound | TacticTrigger::ComputeBound | TacticTrigger::LaunchBound;
    }

    std::string diagnose_missed(const ExplainContext &ctx, int func_idx) const override {
        if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (ctx.hw_model.caps.is_gpu || node.is_output || spec.placement != PlacementKind::ComputeRoot ||
            node.consumers.size() != 1 || node.stages.size() != 1) {
            return {};
        }
        if (!sparse_gather_diagnostic(ctx, func_idx).empty()) {
            return {};
        }
        const MemoryTierSpec *llc = ctx.hw_model.memory.find_tier(MemoryTierId::SLCOrLLC);
        const double llc_cap = llc != nullptr && llc->capacity_bytes > 0 ?
                                   static_cast<double>(llc->capacity_bytes) :
                                   static_cast<double>(ctx.hw_model.raw_profile.cache_hierarchy.slc_or_l3_bytes);
        const double buffer_bytes = effective_root_buffer_bytes(node, spec);
        if (llc_cap > 0.0 && buffer_bytes > llc_cap) {
            return "single-consumer intermediate larger than the last-level cache; fusing it into " +
                   node.consumers[0] + " would avoid the DRAM round trip.";
        }
        return {};
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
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
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_place_func_tactic() {
    return std::make_unique<PlaceFuncTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
