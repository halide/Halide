#include "proposals/TopologyProposals.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "estimates/Estimates.h"
#include "proposals/Builders.h"
#include "schedule/Simulation.h"
#include "synthesis/Legalize.h"
#include "synthesis/StorageGPU.h"
#include "synthesis/Tiling.h"
#include "tactics/TacticSupport.h"
#include "util/Format.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr uint32_t kFuseSubgraphTriggers = TacticTrigger::Seed | TacticTrigger::GroupMerge |
                                           TacticTrigger::CegarPhase | TacticTrigger::LaunchBound |
                                           TacticTrigger::MemoryBound;

constexpr uint32_t kPlaceFuncTriggers = TacticTrigger::Seed | TacticTrigger::GroupMerge |
                                        TacticTrigger::CegarPhase | TacticTrigger::MemoryBound |
                                        TacticTrigger::ComputeBound | TacticTrigger::LaunchBound;

constexpr uint32_t kSplitConsumersTriggers =
    TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase |
    TacticTrigger::GatherScatter | TacticTrigger::MemoryBound | TacticTrigger::LaunchBound;

constexpr uint32_t kSchedulePyramidTriggers = TacticTrigger::Seed | TacticTrigger::GroupMerge;

bool is_nested_placement(PlacementKind pl) {
    return pl == PlacementKind::ComputeAt || pl == PlacementKind::StoreAtComputeAt;
}

void detach_nested_to_root(const ScheduleTree &base, const std::vector<int> &indices,
                           std::vector<EditOp> &edits) {
    for (int idx : indices) {
        if (is_nested_placement(base.funcs[idx].placement)) {
            edits.push_back(PlaceRootOp{idx, /*keep_loops=*/true});
        }
    }
}

int single_root_host_for_sites(const std::vector<std::pair<int, int>> &sites,
                               const std::vector<int> &sink) {
    int host = -1;
    for (const auto &[c_idx, _] : sites) {
        if (c_idx < 0 || static_cast<size_t>(c_idx) >= sink.size() || sink[c_idx] < 0) {
            return -1;
        }
        const int h = sink[c_idx];
        if (host < 0) {
            host = h;
        } else if (host != h) {
            return -1;
        }
    }
    return host;
}

bool compute_producer_box_at_loop(const TacticContext &ctx, const FuncNode &pnode,
                                  const FuncNode &anchor_node, const StageScheduleSpec &anchor_st,
                                  const std::string &at_var, std::vector<int64_t> &pbox_out,
                                  uint64_t &bytes_out) {
    const auto fp = compute_loop_footprint(anchor_node, ctx.trace, anchor_st, at_var);
    if (!fp.has_value()) {
        return false;
    }
    pbox_out = compute_exact_producer_box_extents(ctx.dag, pnode, anchor_node, fp->pure_box);
    bytes_out = compute_box_bytes(pnode, pbox_out);
    return true;
}

bool edge_matches_producer_node(const EdgeFootprint &ef, const FuncNode &node) {
    return ef.producer_idx == node.topo_index ||
           (ef.producer_idx == kInvalidFuncId && ef.producer_name == node.name);
}

std::vector<EditOp> diff_tree_to_edits(const ScheduleTree &base, const ScheduleTree &target) {
    std::vector<int> changed;
    const size_t n = (std::min)(base.funcs.size(), target.funcs.size());
    for (size_t i = 0; i < n; ++i) {
        if (ScheduleTree{{base.funcs[i]}}.structural_hash() !=
            ScheduleTree{{target.funcs[i]}}.structural_hash()) {
            changed.push_back(static_cast<int>(i));
        }
    }
    std::vector<EditOp> edits;
    if (changed.empty()) {
        return edits;
    }
    detach_nested_to_root(base, changed, edits);
    for (auto it = changed.rbegin(); it != changed.rend(); ++it) {
        const int idx = *it;
        const FuncScheduleSpec &bs = base.funcs[idx];
        const FuncScheduleSpec &ts = target.funcs[idx];
        if (ts.placement == PlacementKind::ComputeInline && ts.stagings.empty()) {
            edits.push_back(PlaceInlineOp{idx});
        } else {
            const bool pl_changed =
                (ts.placement != bs.placement || ts.compute_at_func != bs.compute_at_func ||
                 ts.compute_at_var != bs.compute_at_var);
            edits.push_back(ReplaceFuncSpecOp{
                idx, ts, pl_changed ? ScheduleLock::Placement : ScheduleLock::None});
        }
    }
    return edits;
}

double subgraph_eliminated_root_delta_ns(const TacticContext &ctx, const ScheduleTree &base,
                                         const ScheduleTree &cand, const Subgraph &sg) {
    int64_t saved_bytes = 0;
    for (int fi : sg.func_indices) {
        if (fi < 0 || static_cast<size_t>(fi) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &fn = ctx.dag.nodes[fi];
        if (!fn.is_output && base.funcs[fi].placement == PlacementKind::ComputeRoot &&
            cand.funcs[fi].placement != PlacementKind::ComputeRoot) {
            saved_bytes += (std::max)(int64_t{64}, fn.estimated_root_bytes);
        }
    }
    return saved_bytes > 0 ? materialization_delta_ns(ctx, saved_bytes, 1.0) :
                             -0.10 * stage_est_ns(ctx, ctx.dag.nodes[sg.func_indices.back()]);
}

// -----------------------------------------------------------------------------
// Branch 1: Whole-Subgraph Lattice Fusion & Sibling `compute_with` (`FuseSubgraph`)
// -----------------------------------------------------------------------------

bool is_transpose_of_sequential_scan(const FuncGraphInfo &dag, const FuncNode &node) {
    if (!any_stage(node, [](const StageAnalysis &sa) { return sa.has_transposed_access; })) {
        return false;
    }
    bool found = false;
    detail::for_each_direct_producer_id(dag, node, [&](FuncId pid) {
        if (!found) {
            if (const FuncNode *pnode = dag.node_at(pid)) {
                found = any_stage(
                    *pnode, [](const StageAnalysis &sa) { return sa.has_sequential_self_dep; });
            }
        }
    });
    return found;
}

bool is_gather_feeding_higher_rank(const FuncGraphInfo &dag, const FuncNode &node) {
    const bool has_incoming_gather =
        std::any_of(node.incoming_edges.begin(), node.incoming_edges.end(),
                    [](const EdgeFootprint &ef) { return ef.has_data_dependent_gather; });
    if (!has_incoming_gather) {
        return false;
    }
    bool higher = false;
    detail::for_each_direct_consumer_id(dag, node, [&](FuncId cid) {
        if (!higher) {
            if (const FuncNode *cn = dag.node_at(cid);
                cn != nullptr && cn->root_bounds.size() > node.root_bounds.size()) {
                higher = true;
            }
        }
    });
    return higher;
}

bool is_blocking_resample_edge(const EdgeFootprint &ef, const ExecutionHierarchy &hierarchy) {
    if (ef.is_downsample) {
        return true;
    }
    if (!ef.is_upsample) {
        return false;
    }
    if (!hierarchy.has_simt_workgroups() || ef.call_site_count >= 2) {
        return true;
    }
    return std::any_of(ef.stencil_span_per_dim.begin(), ef.stencil_span_per_dim.end(),
                       [](int64_t sp) { return sp >= 2; });
}

bool has_blocking_resample_out(const FuncGraphInfo &dag, const FuncNode &n,
                               const ExecutionHierarchy &hierarchy) {
    bool blocking = false;
    detail::for_each_direct_consumer_id(dag, n, [&](FuncId cid) {
        if (blocking) {
            return;
        }
        const FuncNode *cn = dag.node_at(cid);
        if (!cn) {
            return;
        }
        for (const EdgeFootprint &ef : cn->incoming_edges) {
            if (edge_matches_producer_node(ef, n) && is_blocking_resample_edge(ef, hierarchy)) {
                blocking = true;
                return;
            }
        }
    });
    return blocking;
}

int64_t compute_effective_stencil_area(const FuncGraphInfo &dag, const FuncNode &node,
                                       const std::vector<std::pair<int, int>> &read_sites,
                                       const FuncBitSet &sg_mask,
                                       const ExecutionHierarchy &hierarchy,
                                       bool preserve_gpu_hubs) {
    int64_t area =
        max_outgoing_stencil_span(dag, node, 0) * max_outgoing_stencil_span(dag, node, 1);
    if (hierarchy.has_shared_scratchpad() && preserve_gpu_hubs) {
        return area;
    }
    for (const auto &[c_idx, _] : read_sites) {
        if (!sg_mask.test(c_idx)) {
            continue;
        }
        const FuncNode *cnode = dag.node_at(c_idx);
        if (!cnode) {
            continue;
        }
        const std::vector<int64_t> unit_box(cnode->root_bounds.size(), 1);
        const std::vector<int64_t> ebox =
            compute_exact_producer_box_extents(dag, node, *cnode, unit_box);
        int64_t site_area = 1;
        for (size_t d = 0; d < ebox.size() && d < 2; ++d) {
            site_area *= (std::max<int64_t>)(1, ebox[d]);
        }
        area = (std::max)(area, site_area);
    }
    return area;
}

bool blocks_transitive_stencil_chain(const FuncGraphInfo &dag, const ScheduleTree &cand,
                                     const FuncNode &node, int64_t stencil_area,
                                     const ExecutionHierarchy &hierarchy,
                                     const TacticsConfig &ttune) {
    if (stencil_area < ttune.multi_consumer_stencil_min_area &&
        !has_blocking_resample_out(dag, node, hierarchy)) {
        return false;
    }
    bool blocks = false;
    detail::for_each_direct_consumer_id(dag, node, [&](FuncId cid) {
        if (blocks) {
            return;
        }
        const FuncNode *cn = dag.node_at(cid);
        if (!cn) {
            return;
        }
        if (hierarchy.has_simt_workgroups()) {
            const FuncScheduleSpec *cs = cand.spec_for(*cn);
            if (cs != nullptr && cs->placement == PlacementKind::ComputeRoot) {
                return;
            }
        }
        const int64_t cons_area =
            max_outgoing_stencil_span(dag, *cn, 0) * max_outgoing_stencil_span(dag, *cn, 1);
        if (cons_area >= 2 || has_blocking_resample_out(dag, *cn, hierarchy)) {
            blocks = true;
        }
    });
    return blocks;
}

bool is_preserved_gpu_hub(const FuncGraphInfo &dag, const FuncNode &node,
                          const std::vector<std::pair<int, int>> &read_sites, int total_call_sites,
                          int64_t stencil_area, int64_t alu, const TacticsConfig &ttune) {
    const bool has_incoming_stencil = std::any_of(
        node.incoming_edges.begin(), node.incoming_edges.end(), [](const EdgeFootprint &ef) {
            const int64_t sx = ef.stencil_span_per_dim.size() >= 1 ? ef.stencil_span_per_dim[0] : 1;
            const int64_t sy = ef.stencil_span_per_dim.size() >= 2 ? ef.stencil_span_per_dim[1] : 1;
            return sx > 1 || sy > 1 || ef.is_downsample;
        });
    bool has_cross_channel_out = false;
    detail::for_each_direct_consumer_id(dag, node, [&](FuncId cid) {
        if (has_cross_channel_out) {
            return;
        }
        const FuncNode *cn = dag.node_at(cid);
        if (!cn) {
            return;
        }
        for (const EdgeFootprint &ef : cn->incoming_edges) {
            if (!edge_matches_producer_node(ef, node)) {
                continue;
            }
            for (size_t d = 2; d < ef.stencil_span_per_dim.size(); ++d) {
                if (ef.stencil_span_per_dim[d] > 1) {
                    has_cross_channel_out = true;
                    return;
                }
            }
        }
    });
    const bool high_fanout_hub =
        (static_cast<int>(node.consumers.size()) >= ttune.shared_hub_min_consumers);
    const bool multi_call_hub = (total_call_sites >= ttune.shared_hub_min_consumers &&
                                 ((stencil_area > 1 && has_incoming_stencil) ||
                                  has_cross_channel_out || alu >= ttune.gpu_inline_small_alu_ops));
    return (node.consumers.size() >= 2 || read_sites.size() >= 2 || multi_call_hub) &&
           (stencil_area > 1 || high_fanout_hub || multi_call_hub ||
            (read_sites.size() == 1 && alu >= ttune.gpu_inline_small_alu_ops / 2));
}

bool should_inline_in_lattice(const FuncGraphInfo &dag, const ScheduleTree &cand,
                              const FuncNode &node,
                              const std::vector<std::pair<int, int>> &read_sites,
                              const std::set<int> &sg_set, const FuncBitSet &sg_mask,
                              const HardwareModel &hw_model, const TuningConfig &tuning,
                              bool allow_inline, bool preserve_gpu_hubs = false) {
    const GrammarConfig &gtune = tuning.grammar;
    const TacticsConfig &ttune = tuning.tactics;
    const ExecutionHierarchy &hierarchy = hw_model.hierarchy;
    const bool has_simt = hierarchy.has_simt_workgroups();
    const bool shared_scratch = hierarchy.has_shared_scratchpad();
    if (!can_inline_func(node)) {
        return false;
    }
    const int64_t alu = total_node_alu_ops(node);
    if (is_sparse_work_reducing_producer(dag, node, gtune.sparse_inline_max_work_ratio)) {
        return true;
    }
    if (has_simt && read_sites.size() <= 2 && num_func_stages(node) == 1 &&
        alu <= gtune.max_inlined_ast_ops &&
        static_cast<uint64_t>((std::max<int64_t>)(0, node.estimated_root_bytes)) >=
            gtune.large_gpu_table_inline_bytes) {
        return true;
    }
    if (any_outgoing_edge_has_gather(dag, node) ||
        (!has_simt && is_transpose_of_sequential_scan(dag, node)) ||
        is_gather_feeding_higher_rank(dag, node)) {
        return false;
    }

    const int boundary_cap = (std::max)(24, gtune.max_inlined_ast_ops / 2);
    bool all_ext_cut_prods = !node.producers.empty();
    if (all_ext_cut_prods) {
        detail::for_each_direct_producer_id(dag, node, [&](FuncId pid) {
            if (!all_ext_cut_prods) {
                return;
            }
            const FuncNode *p = dag.node_at(pid);
            if (p == nullptr || (!p->is_structural_cut && !p->has_boundary_clamp_select &&
                                 !(p->is_wrapper && p->producers.empty()))) {
                all_ext_cut_prods = false;
            }
        });
    }
    const bool is_ext_cut_boundary_wrap =
        node.has_boundary_clamp_select && node.stages.size() == 1 && node.consumers.size() == 1 &&
        node.stages[0].ops.loads == 1 && node.stages[0].ops.float_ops == 0 && alu <= boundary_cap &&
        all_ext_cut_prods;
    if (!allow_inline) {
        if (has_simt && (is_pure_input_boundary_wrapper(dag, node, alu, boundary_cap) ||
                         is_ext_cut_boundary_wrap)) {
            return true;
        }
        return node.is_wrapper && node.producers.empty() && !node.has_boundary_clamp_select;
    }
    if ((node.is_wrapper && node.producers.empty()) ||
        is_pure_input_boundary_wrapper(dag, node, alu, boundary_cap) || is_ext_cut_boundary_wrap ||
        is_zero_alu_alias(dag, node,
                          /*allow_gpu_shared_hub_producer=*/preserve_gpu_hubs && shared_scratch)) {
        return true;
    }

    const int64_t stencil_area = compute_effective_stencil_area(dag, node, read_sites, sg_mask,
                                                                hierarchy, preserve_gpu_hubs);
    if (blocks_transitive_stencil_chain(dag, cand, node, stencil_area, hierarchy, ttune)) {
        return false;
    }
    int total_call_sites = 0;
    detail::for_each_direct_consumer_id(dag, node, [&](FuncId cid) {
        if (const FuncNode *cn = dag.node_at(cid)) {
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (edge_matches_producer_node(ef, node)) {
                    total_call_sites += (std::max)(1, ef.call_site_count);
                }
            }
        }
    });
    if (num_func_stages(node) == 1 && node.consumers.size() == 1 &&
        alu <= gtune.max_inlined_ast_ops) {
        const FuncNode *cn = !node.consumer_indices.empty() ?
                                 dag.node_at(node.consumer_indices[0]) :
                                 dag.find_node(node.consumers[0]);
        if (cn != nullptr && any_stage(*cn, [](const StageAnalysis &sa) {
                return sa.rvar_mux_branch_factor >= 2;
            })) {
            return true;
        }
    }
    if (preserve_gpu_hubs && shared_scratch &&
        is_preserved_gpu_hub(dag, node, read_sites, total_call_sites, stencil_area, alu, ttune)) {
        return false;
    }

    const bool pw =
        (all_outgoing_edges_pointwise(dag, node) ||
         (has_simt && !has_blocking_resample_out(dag, node, hierarchy) && total_call_sites == 1)) &&
        (stencil_area <= 1);
    const int pw_max_fanout = has_simt ? gtune.inline_max_fanout : 1;
    if (static_cast<int>(read_sites.size()) <= pw_max_fanout && pw &&
        alu <= gtune.max_inlined_ast_ops) {
        return true;
    }
    if (!has_simt && stencil_area >= ttune.multi_consumer_stencil_min_area &&
        read_sites.size() >= 2 && alu > ttune.multi_consumer_stencil_inline_max_alu) {
        return false;
    }

    const int64_t small_alu_cap =
        has_simt ? (std::max<int64_t>)(ttune.gpu_inline_small_alu_ops, gtune.inline_small_alu_ops) :
                   gtune.inline_small_alu_ops;
    const bool in_sg_pw = all_in_subgraph_edges_pointwise(dag, node, sg_set) && (stencil_area <= 1);
    const int64_t eff_alu_cap =
        ((stencil_area <= 1 || in_sg_pw) && num_func_stages(node) == 1) ?
            (std::max<int64_t>)(small_alu_cap, gtune.max_inlined_ast_ops / 3) :
            small_alu_cap;
    if (alu <= eff_alu_cap) {
        int eff_fanout = static_cast<int>(read_sites.size());
        if (eff_fanout > gtune.inline_max_fanout && stencil_area <= 1 &&
            eff_fanout < ttune.inline_max_realized_siblings) {
            const std::vector<int> sinks = root_host_indices(dag, cand);
            FuncBitSet distinct_hosts(dag.nodes.size());
            int extra_hosts = 0;
            for (const auto &[c_idx, _] : read_sites) {
                const int h =
                    (c_idx >= 0 && static_cast<size_t>(c_idx) < sinks.size() && sinks[c_idx] >= 0) ?
                        sinks[c_idx] :
                        c_idx;
                if (h >= 0 && static_cast<size_t>(h) < dag.nodes.size()) {
                    distinct_hosts.set(h);
                } else {
                    ++extra_hosts;
                }
            }
            eff_fanout = static_cast<int>(distinct_hosts.count()) + extra_hosts;
        }
        if (eff_fanout <= gtune.inline_max_fanout) {
            return true;
        }
    }
    return node.prefer_inline;
}

bool try_fuse_gpu_producer_in_lattice(const TacticContext &ctx, ScheduleTree &cand, int idx,
                                      const FuncNode &node, int common_host, const FuncNode &hnode,
                                      const FuncScheduleSpec &hspec,
                                      const std::vector<std::pair<int, int>> &read_sites,
                                      const std::string &outer_var, const std::string &inner_var,
                                      const std::vector<int64_t> &pbox,
                                      SharedMemoryLivenessArena &shared_arena) {
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const uint64_t reg_cap =
        static_cast<uint64_t>((std::max)(16, ctx.tuning.grammar.gpu_thread_local_max_bytes));
    const bool direct_to_host = (read_sites.size() == 1 && read_sites[0].first == common_host);
    const bool is_boundary_wrap =
        is_pure_input_boundary_wrapper(ctx.dag, node, total_node_alu_ops(node),
                                       (std::max)(24, ctx.tuning.grammar.max_inlined_ast_ops / 2));
    if (direct_to_host && !inner_var.empty() && !is_boundary_wrap &&
        !any_outgoing_edge_has_gather(ctx.dag, node)) {
        const auto inner_fp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], inner_var);
        if (inner_fp.has_value()) {
            const std::vector<int64_t> tbox =
                compute_exact_producer_box_extents(ctx.dag, node, hnode, inner_fp->pure_box);
            const uint64_t tbox_bytes = compute_box_bytes(node, tbox);
            bool thread_private = !tbox.empty();
            for (size_t d = 0; d < (std::min)(size_t{2}, tbox.size()); ++d) {
                const int64_t host_ext = d < inner_fp->pure_box.size() ? inner_fp->pure_box[d] : 1;
                if (tbox[d] > host_ext) {
                    thread_private = false;
                    break;
                }
            }
            if (thread_private &&
                any_stage(node, [](const StageAnalysis &sa) { return sa.has_scatter_store; })) {
                for (size_t d = 2; d < tbox.size() && d < inner_fp->pure_box.size(); ++d) {
                    if (tbox[d] > inner_fp->pure_box[d] &&
                        max_outgoing_stencil_span(ctx.dag, node, static_cast<int>(d)) > 1) {
                        thread_private = false;
                        break;
                    }
                }
            }
            if (thread_private && tbox_bytes > 0 && tbox_bytes <= reg_cap &&
                place_compute_at(cand, ctx.dag, idx, hnode.name, inner_var, MemoryType::Register,
                                 /*hoist_storage=*/false)) {
                FuncScheduleSpec &ps = cand.funcs[idx];
                ps.bound_extents.clear();
                const std::vector<std::string> pargs = get_pure_storage_args(node);
                for (size_t d = 0; d < pargs.size() && d < tbox.size(); ++d) {
                    if (tbox[d] >= 1 && tbox[d] <= ttune.max_register_bound_extent) {
                        ps.bound_extents.push_back(
                            BoundExtentSpec{pargs[d], static_cast<int>(tbox[d])});
                    }
                }
                ScopeTilePlan reg_plan = ScopeTilePlan::for_hierarchy(ctx.hw_model.hierarchy);
                reg_plan.lattice_level = FusionDepth::InnerSubtileComputeAt;
                apply_stage_schedules(ps, node, ctx.trace, ctx.target, ctx.hw_model, reg_plan,
                                      ctx.tuning.grammar, &tbox);
                return true;
            }
        }
    }

    const int death = compute_gpu_shared_death_step(ctx.dag, cand, common_host, idx, read_sites);
    const int raw_align_m = compute_coprime_stride_modulus(node, pbox, MemoryTierId::GPUShared, 1,
                                                           ctx.hw_model, ctx.tuning.grammar);
    const int align_m =
        (raw_align_m > 1 && (raw_align_m & (raw_align_m - 1)) == 0) ? raw_align_m : 0;
    std::vector<int64_t> aligned_pbox = pbox;
    if (align_m > 1 && !aligned_pbox.empty() && aligned_pbox[0] > 0) {
        aligned_pbox[0] = ((aligned_pbox[0] + align_m - 1) / align_m) * align_m;
    }
    const uint64_t aligned_bytes = compute_box_bytes(node, aligned_pbox);
    if (aligned_bytes == 0 || !shared_arena.can_fit(common_host, idx, death, aligned_bytes) ||
        !place_compute_at(cand, ctx.dag, idx, hnode.name, outer_var, MemoryType::GPUShared,
                          /*hoist_storage=*/false)) {
        return false;
    }

    ScopeTilePlan sh_plan = ScopeTilePlan::for_hierarchy(ctx.hw_model.hierarchy);
    sh_plan.workgroup_x = ttune.shared_merge_block_x;
    sh_plan.workgroup_y = ttune.shared_merge_block_y;
    const auto [hbx, hby] = extract_effective_gpu_threads(hspec, sh_plan);
    sh_plan.workgroup_x = hbx;
    sh_plan.workgroup_y = hby;
    for (const StageScheduleSpec &hst : hspec.stages) {
        for (const LoopBinding &lb : hst.bindings) {
            if (lb.annotation == LoopAnnotation::GPULane) {
                sh_plan.use_subgroup_lanes = true;
                break;
            }
        }
    }
    if (hspec.tile_x >= hbx * 2 && hbx > 0 && !pbox.empty() && pbox[0] >= hbx * 2) {
        const int hcx = hspec.tile_x / hbx;
        if (hcx >= 2 && hcx <= ctx.tuning.grammar.max_register_tile_dim) {
            sh_plan.micro_x = hcx;
        }
    }
    apply_stage_schedules(cand.funcs[idx], node, ctx.trace, ctx.target, ctx.hw_model, sh_plan,
                          ctx.tuning.grammar, &pbox);
    if (align_m > 1 && !node.root_bounds.empty()) {
        set_storage_layout(cand, idx, {}, node.root_bounds[0].var, align_m);
    }
    shared_arena.reserve(common_host, idx, death, aligned_bytes);
    return true;
}

bool try_fuse_cpu_zero_halo_multistage(const TacticContext &ctx, ScheduleTree &cand, int idx,
                                       const FuncNode &node, int common_host, const FuncNode &hnode,
                                       const FuncScheduleSpec &hspec,
                                       const std::vector<std::pair<int, int>> &read_sites,
                                       const std::string &inner_var, uint64_t eff_ring_bytes,
                                       uint64_t stack_budget, uint64_t l2_budget,
                                       std::vector<uint64_t> &active_l2) {
    if (read_sites.size() != 1 || any_outgoing_edge_has_gather(ctx.dag, node)) {
        return false;
    }
    const int64_t sx = max_outgoing_stencil_span(ctx.dag, node, 0);
    const int64_t sy = max_outgoing_stencil_span(ctx.dag, node, 1);

    auto try_place_local = [&](const std::string &at_var, FusionDepth depth, uint64_t max_bytes,
                               bool allow_auto_mem) {
        std::vector<int64_t> box;
        uint64_t bytes = 0;
        if (at_var.empty() ||
            !compute_producer_box_at_loop(ctx, node, hnode, hspec.stages[0], at_var, box, bytes) ||
            bytes == 0 || bytes > max_bytes ||
            (allow_auto_mem &&
             (bytes >= eff_ring_bytes || active_l2[common_host] + bytes > l2_budget))) {
            return false;
        }
        const MemoryType mem =
            (!allow_auto_mem || bytes <= stack_budget) ? MemoryType::Stack : MemoryType::Auto;
        if (!place_compute_at(cand, ctx.dag, idx, hnode.name, at_var, mem,
                              /*hoist_storage=*/false)) {
            return false;
        }
        retile_attached(cand.funcs[idx], node, ctx, depth, &box);
        active_l2[common_host] += bytes;
        return true;
    };

    if (sx <= 1 && sy <= 1) {
        if (any_stage(node,
                      [](const StageAnalysis &sa) { return sa.has_pure_invariant_rvar_control; }) &&
            try_place_local(inner_var, FusionDepth::SlidingRing, stack_budget, false)) {
            return true;
        }
        const SimulatedStage hsim = simulate_stage_loops(hnode, ctx.trace, hspec.stages[0]);
        std::string xo_var;
        bool below_inner = false;
        for (int k = static_cast<int>(hsim.inner_to_outer.size()) - 1; hsim.valid && k >= 0; --k) {
            const SimulatedLoop &sl = hsim.inner_to_outer[k];
            if (sl.var == inner_var) {
                below_inner = true;
            } else if (below_inner && !sl.is_rvar && sl.annotation == LoopAnnotation::Serial &&
                       sl.var.find("pg_xo") == 0) {
                xo_var = sl.var;
                break;
            }
        }
        if (try_place_local(xo_var, FusionDepth::InnerSubtileComputeAt, stack_budget, false)) {
            return true;
        }
    }

    return sy <= 1 && active_l2[common_host] + eff_ring_bytes > l2_budget &&
           try_place_local(inner_var, FusionDepth::SlidingRing, l2_budget, true);
}

bool try_fuse_cpu_producer_in_lattice(const TacticContext &ctx, ScheduleTree &cand, int idx,
                                      const FuncNode &node, int common_host, const FuncNode &hnode,
                                      const FuncScheduleSpec &hspec,
                                      const std::vector<std::pair<int, int>> &read_sites,
                                      const std::string &outer_var, const std::string &inner_var,
                                      const std::vector<int64_t> &pbox, uint64_t pbox_bytes,
                                      FusionDepth target_level, uint64_t stack_budget,
                                      uint64_t l2_budget, std::vector<std::vector<int64_t>> &box_of,
                                      std::vector<uint64_t> &active_l2) {
    const bool no_scatter_or_scan = !any_stage(node, [](const StageAnalysis &sa) {
        return sa.has_scatter_store || sa.has_sequential_self_dep;
    });
    if (target_level == FusionDepth::SlidingRing && !inner_var.empty() &&
        node.root_bounds.size() >= 2 && no_scatter_or_scan) {
        int64_t req_span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
        if (const auto inner_fp =
                compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], inner_var)) {
            for (const auto &[c_idx, _] : read_sites) {
                if (c_idx >= 0 && static_cast<size_t>(c_idx) < ctx.dag.nodes.size()) {
                    const std::vector<int64_t> ybox = compute_exact_producer_box_extents(
                        ctx.dag, node, ctx.dag.nodes[c_idx], inner_fp->pure_box);
                    if (ybox.size() >= 2) {
                        req_span_y = (std::max)(req_span_y, ybox[1]);
                    }
                }
            }
            const std::vector<int64_t> hybox =
                compute_exact_producer_box_extents(ctx.dag, node, hnode, inner_fp->pure_box);
            if (hybox.size() >= 2) {
                req_span_y = (std::max)(req_span_y, hybox[1]);
            }
        }
        int fold_f = 0;
        if (num_func_stages(node) == 1 && req_span_y >= 2 &&
            req_span_y <= ctx.tuning.tactics.max_sliding_span_y) {
            fold_f = compute_sliding_fold_factor(req_span_y + 1, node.root_bounds[1].extent_est,
                                                 ctx.tuning.tactics.max_sliding_fold);
        }
        uint64_t eff_ring_bytes = pbox_bytes;
        if (fold_f > 0 && pbox.size() >= 2 && pbox[1] > fold_f) {
            eff_ring_bytes =
                (pbox_bytes * static_cast<uint64_t>(fold_f) + static_cast<uint64_t>(pbox[1]) - 1) /
                static_cast<uint64_t>(pbox[1]);
        } else if (fold_f == 0 && num_func_stages(node) >= 2 &&
                   try_fuse_cpu_zero_halo_multistage(ctx, cand, idx, node, common_host, hnode,
                                                     hspec, read_sites, inner_var, eff_ring_bytes,
                                                     stack_budget, l2_budget, active_l2)) {
            return true;
        }
        if (active_l2[common_host] + eff_ring_bytes <= l2_budget &&
            place_sliding_window(cand, ctx.dag, idx, hnode.name, outer_var, inner_var,
                                 fold_f > 0 ? node.root_bounds[1].var : std::string{}, fold_f)) {
            std::vector<int64_t> slide_box = pbox;
            if (slide_box.size() >= 2) {
                slide_box[1] = 1;
            }
            retile_attached(cand.funcs[idx], node, ctx, FusionDepth::SlidingRing, &slide_box);
            active_l2[common_host] += eff_ring_bytes;
            return true;
        }
    }

    const MemoryType mem = (pbox_bytes <= stack_budget) ? MemoryType::Stack : MemoryType::Auto;
    if (active_l2[common_host] + pbox_bytes <= l2_budget &&
        place_compute_at(cand, ctx.dag, idx, hnode.name, outer_var, mem, /*hoist_storage=*/false)) {
        retile_attached(cand.funcs[idx], node, ctx, FusionDepth::OuterTileComputeAt, &pbox);
        active_l2[common_host] += pbox_bytes;
        return true;
    }

    // Per-row L1/Stack fallback when outer strip exceeds L2.
    if (read_sites.size() != 1 || any_outgoing_edge_has_gather(ctx.dag, node) ||
        max_outgoing_stencil_span(ctx.dag, node, 1) > 1 || !no_scatter_or_scan) {
        return false;
    }
    const int sole_cidx = read_sites[0].first;
    const FuncNode *target_anc = &hnode;
    const FuncScheduleSpec *target_spec = &hspec;
    std::string target_var = inner_var;
    if (sole_cidx >= 0 && sole_cidx != common_host &&
        static_cast<size_t>(sole_cidx) < ctx.dag.nodes.size()) {
        const FuncNode &cn = ctx.dag.nodes[sole_cidx];
        const FuncScheduleSpec &cs = cand.funcs[sole_cidx];
        if ((cs.placement == PlacementKind::ComputeAt ||
             cs.placement == PlacementKind::StoreAtComputeAt) &&
            !cs.stages.empty() && cn.root_bounds.size() >= 2) {
            const std::string &cy_var = cn.root_bounds[1].var;
            const SimulatedStage csim = simulate_stage_loops(cn, ctx.trace, cs.stages[0]);
            if (csim.valid && std::any_of(csim.inner_to_outer.begin(), csim.inner_to_outer.end(),
                                          [&](const SimulatedLoop &sl) {
                                              return !sl.is_rvar && sl.var == cy_var &&
                                                     sl.annotation == LoopAnnotation::Serial;
                                          })) {
                target_anc = &cn;
                target_spec = &cs;
                target_var = cy_var;
            }
        }
    }
    if (target_var.empty()) {
        return false;
    }
    const auto rfp =
        compute_loop_footprint(*target_anc, ctx.trace, target_spec->stages[0], target_var);
    if (!rfp.has_value()) {
        return false;
    }
    std::vector<int64_t> anc_box = rfp->pure_box;
    if (target_anc != &hnode && !box_of[target_anc->topo_index].empty()) {
        const auto &cb = box_of[target_anc->topo_index];
        for (size_t d = 0; d < anc_box.size() && d < cb.size(); ++d) {
            anc_box[d] = (std::min)(anc_box[d], cb[d]);
        }
    }
    const std::vector<int64_t> rbox =
        compute_exact_producer_box_extents(ctx.dag, node, *target_anc, anc_box);
    const uint64_t rbytes = compute_box_bytes(node, rbox);
    if ((rbox.size() >= 2 && rbox[1] > 1) || rbytes == 0 || rbytes >= pbox_bytes ||
        active_l2[common_host] + rbytes > l2_budget ||
        !place_compute_at(cand, ctx.dag, idx, target_anc->name, target_var,
                          rbytes <= stack_budget ? MemoryType::Stack : MemoryType::Auto, false)) {
        return false;
    }
    retile_attached(cand.funcs[idx], node, ctx, FusionDepth::OuterTileComputeAt, &rbox);
    box_of[idx] = rbox;
    active_l2[common_host] += rbytes;
    return true;
}

bool sweep_subgraph_lattice(const TacticContext &ctx, const Subgraph &sg, FusionDepth target_level,
                            bool allow_inline, ScheduleTree &cand,
                            bool keep_high_fanout_root = false, bool preserve_gpu_hubs = false) {
    const ExecutionHierarchy &hierarchy = ctx.hw_model.hierarchy;
    const bool has_simt = hierarchy.has_simt_workgroups();
    const bool shared_scratch = hierarchy.has_shared_scratchpad();
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    const uint64_t l2_budget = tier_budget_bytes(ctx, MemoryTierId::L2);
    const uint64_t l1_budget = tier_budget_bytes(ctx, MemoryTierId::L1D);

    const std::set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    FuncBitSet sg_mask(ctx.dag.nodes.size());
    for (int fi : sg.func_indices) {
        sg_mask.set(fi);
    }
    FuncBitSet cut_mask(ctx.dag.nodes.size());
    for (int ci : sg.root_cut_func_indices) {
        cut_mask.set(ci);
    }
    std::vector<int> order = sg.func_indices;
    std::sort(order.begin(), order.end(), std::greater<int>());

    SharedMemoryLivenessArena shared_arena;
    shared_arena.reset(ctx.dag.nodes.size(), shared_budget);
    std::vector<uint64_t> active_l2(ctx.dag.nodes.size(), 0);
    std::vector<std::vector<int64_t>> box_of(ctx.dag.nodes.size());
    FuncBitSet cand_anchored = compute_anchored_func_mask(ctx.dag, cand);
    const int sink_idx = sg.func_indices.back();
    bool changed = false;

    for (int idx : order) {
        if (idx < 0 || static_cast<size_t>(idx) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[idx];
        FuncScheduleSpec &spec = cand.funcs[idx];
        if (node.is_output || is_extern_func(node) || cut_mask.test(idx) ||
            spec.has_lock(ScheduleLock::Placement)) {
            if (spec.placement == PlacementKind::ComputeRoot && !spec.stages.empty()) {
                std::string ov, iv;
                if (find_root_host_anchors(node, ctx.trace, cand, has_simt, &ov, &iv)) {
                    if (const auto fp =
                            compute_loop_footprint(node, ctx.trace, spec.stages[0], ov)) {
                        box_of[idx] = fp->pure_box;
                    }
                }
            }
            continue;
        }

        const auto read_sites = collect_effective_read_sites(ctx.dag, cand, idx);
        if (read_sites.empty() || (!has_simt && is_transpose_of_sequential_scan(ctx.dag, node))) {
            continue;
        }

        const bool only_direct_sink = (read_sites.size() == 1 && read_sites[0].first == sink_idx);
        const bool is_shared_hub =
            (static_cast<int>(node.consumers.size()) >= ttune.shared_hub_min_consumers ||
             (node.consumers.size() == 2 &&
              total_node_alu_ops(node) > ctx.tuning.grammar.max_inlined_ast_ops / 2));
        if (!has_simt && keep_high_fanout_root && is_shared_hub && !only_direct_sink) {
            if (spec.placement != PlacementKind::ComputeRoot) {
                const bool was_attached =
                    !spec.compute_at_func.empty() || !spec.store_at_func.empty();
                place_root(cand, ctx.dag, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                           ctx.tuning.grammar, idx);
                if (was_attached) {
                    cand_anchored = compute_anchored_func_mask(ctx.dag, cand);
                }
            }
            if (!spec.has_lock(ScheduleLock::Stages) && node.root_bounds.size() >= 2) {
                const int eff_threads = (std::max)(1, hierarchy.parallel_units);
                const int target_tasks =
                    (std::max)(eff_threads * (std::max)(1, ttune.cpu_wave_tasks_per_thread), 8);
                const int64_t ext_y = (std::max<int64_t>)(1, node.root_bounds[1].extent_est);
                ScopeTilePlan rplan = ScopeTilePlan::for_hierarchy(hierarchy);
                rplan.lattice_level = FusionDepth::AllRoot;
                rplan.tile_y = static_cast<int>(
                    std::clamp<int64_t>((ext_y + target_tasks - 1) / target_tasks, 4,
                                        (std::max)(4, ttune.max_tile_y_factor / 4)));
                rplan.fuse_outer_parallel = true;
                apply_stage_schedules(spec, node, ctx.trace, ctx.target, ctx.hw_model, rplan,
                                      ctx.tuning.grammar);
                const int nat_v = natural_vector_lanes(node, ctx.hw_model.raw_profile);
                if (nat_v >= 2 && !node.root_bounds.empty()) {
                    set_storage_layout(cand, idx, {}, node.root_bounds[0].var, nat_v);
                }
                changed = true;
            }
            continue;
        }

        const bool fuse_sink_tail_hub =
            (!has_simt && keep_high_fanout_root && is_shared_hub && only_direct_sink);
        const bool inline_between_hubs =
            (!has_simt && keep_high_fanout_root && allow_inline && can_inline_func(node) &&
             num_func_stages(node) == 1 && node.consumers.size() == 1 &&
             !any_outgoing_edge_has_gather(ctx.dag, node) &&
             std::none_of(node.incoming_edges.begin(), node.incoming_edges.end(),
                          [](const EdgeFootprint &ef) { return ef.has_data_dependent_gather; }) &&
             total_node_alu_ops(node) <= ctx.tuning.grammar.max_inlined_ast_ops &&
             max_outgoing_stencil_span(ctx.dag, node, 0) <= 1 &&
             max_outgoing_stencil_span(ctx.dag, node, 1) <= 1);
        if ((!fuse_sink_tail_hub &&
             should_inline_in_lattice(ctx.dag, cand, node, read_sites, sg_set, sg_mask,
                                      ctx.hw_model, ctx.tuning, allow_inline, preserve_gpu_hubs)) ||
            inline_between_hubs) {
            if (spec.placement != PlacementKind::ComputeInline) {
                const bool was_attached =
                    !spec.compute_at_func.empty() || !spec.store_at_func.empty();
                if (!cand_anchored.test(idx) && place_inline(cand, ctx.dag, idx)) {
                    changed = true;
                    if (was_attached) {
                        cand_anchored = compute_anchored_func_mask(ctx.dag, cand);
                    }
                }
            }
            continue;
        }

        const std::vector<int> sinks = root_host_indices(ctx.dag, cand);
        const int common_host = single_root_host_for_sites(read_sites, sinks);
        if (common_host < 0 || common_host == idx || cand_anchored.test(idx)) {
            continue;
        }
        const FuncNode &hnode = ctx.dag.nodes[common_host];
        const FuncScheduleSpec &hspec = cand.funcs[common_host];
        std::string outer_var, inner_var;
        if (hspec.stages.empty() ||
            !find_root_host_anchors(hnode, ctx.trace, cand, has_simt, &outer_var, &inner_var)) {
            continue;
        }
        const auto outer_fp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], outer_var);
        if (!outer_fp.has_value()) {
            continue;
        }
        if (box_of[common_host].empty()) {
            box_of[common_host] = outer_fp->pure_box;
        }
        std::vector<int64_t> pbox;
        for (const auto &[c_idx, _] : read_sites) {
            if (c_idx < 0 || static_cast<size_t>(c_idx) >= ctx.dag.nodes.size()) {
                continue;
            }
            const FuncNode &cnode = ctx.dag.nodes[c_idx];
            const std::vector<int64_t> &cbox =
                !box_of[c_idx].empty() ? box_of[c_idx] : outer_fp->pure_box;
            const std::vector<int64_t> req =
                compute_exact_producer_box_extents(ctx.dag, node, cnode, cbox);
            if (pbox.empty()) {
                pbox = req;
            } else {
                for (size_t d = 0; d < pbox.size() && d < req.size(); ++d) {
                    pbox[d] = (std::max)(pbox[d], req[d]);
                }
            }
        }
        if (pbox.empty()) {
            pbox = compute_exact_producer_box_extents(ctx.dag, node, hnode, outer_fp->pure_box);
        }
        box_of[idx] = pbox;
        const uint64_t pbox_bytes = compute_box_bytes(node, pbox);
        const uint64_t root_bytes =
            static_cast<uint64_t>((std::max<int64_t>)(1, node.estimated_root_bytes));
        if (pbox_bytes >= root_bytes && root_bytes > l1_budget) {
            continue;
        }

        const bool was_attached = !spec.compute_at_func.empty() || !spec.store_at_func.empty();
        bool fused = false;
        if (shared_scratch) {
            fused = try_fuse_gpu_producer_in_lattice(ctx, cand, idx, node, common_host, hnode,
                                                     hspec, read_sites, outer_var, inner_var, pbox,
                                                     shared_arena);
        } else {
            fused = try_fuse_cpu_producer_in_lattice(
                ctx, cand, idx, node, common_host, hnode, hspec, read_sites, outer_var, inner_var,
                pbox, pbox_bytes, target_level, stack_budget, l2_budget, box_of, active_l2);
        }
        if (fused) {
            changed = true;
            if (was_attached) {
                cand_anchored = compute_anchored_func_mask(ctx.dag, cand);
            } else {
                const FuncId aid = ctx.dag.find_node_index(spec.compute_at_func);
                if (aid != kInvalidFuncId) {
                    cand_anchored.set(aid);
                }
                const FuncId sid = ctx.dag.find_node_index(spec.store_at_func);
                if (sid != kInvalidFuncId) {
                    cand_anchored.set(sid);
                }
            }
        }
    }

    for (int idx : order) {
        if (idx < 0 || static_cast<size_t>(idx) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[idx];
        const FuncScheduleSpec &spec = cand.funcs[idx];
        if (!node.is_output && !is_extern_func(node) && !cut_mask.test(idx) &&
            !spec.has_lock(ScheduleLock::Placement) &&
            spec.placement == PlacementKind::ComputeRoot && has_simt && !allow_inline) {
            return false;
        }
    }
    if (!has_simt && keep_high_fanout_root) {
        try_apply_sibling_compute_with(cand, ctx.dag, ctx.trace, sg);
    }
    return changed;
}

struct StencilChainInfo {
    std::vector<int> chain;
    int inline_tail_idx = -1;
    int boundary_wrap_idx = -1;
};

bool is_pure_2d_func(const FuncNode &n) {
    return !is_extern_func(n) && n.stages.size() == 1 && n.stages[0].is_pure &&
           n.root_bounds.size() == 2;
}

int find_2d_stencil_predecessor(const FuncGraphInfo &dag, const FuncNode &cn,
                                const FuncBitSet &sg_mask) {
    for (const EdgeFootprint &ef : cn.incoming_edges) {
        const FuncNode *pn = edge_producer_node(dag, ef);
        if (!pn || !sg_mask.test(pn->topo_index) || pn->consumers.size() != 1 ||
            !is_pure_2d_func(*pn) || ef.has_data_dependent_gather || ef.is_downsample ||
            ef.is_upsample) {
            continue;
        }
        const int64_t sx = !ef.stencil_span_per_dim.empty() ? ef.stencil_span_per_dim[0] : 1;
        const int64_t sy = ef.stencil_span_per_dim.size() >= 2 ? ef.stencil_span_per_dim[1] : 1;
        if (sx >= 2 || sy >= 2) {
            return pn->topo_index;
        }
    }
    return -1;
}

StencilChainInfo detect_linear_2d_stencil_chain(const FuncGraphInfo &dag, const Subgraph &sg) {
    StencilChainInfo info;
    FuncBitSet sg_mask(dag.nodes.size());
    for (int fi : sg.func_indices) {
        sg_mask.set(fi);
    }
    int cur = sg.func_indices.back();
    std::vector<int> rev_chain;
    FuncBitSet seen_chain(dag.nodes.size());

    if (cur >= 0 && static_cast<size_t>(cur) < dag.nodes.size()) {
        const FuncNode &sn = dag.nodes[cur];
        if (is_pure_2d_func(sn) && sn.incoming_edges.size() == 1) {
            const EdgeFootprint &ef0 = sn.incoming_edges[0];
            const FuncNode *pn0 = edge_producer_node(dag, ef0);
            const int64_t sx0 = !ef0.stencil_span_per_dim.empty() ? ef0.stencil_span_per_dim[0] : 1;
            const int64_t sy0 =
                ef0.stencil_span_per_dim.size() >= 2 ? ef0.stencil_span_per_dim[1] : 1;
            if (pn0 && sg_mask.test(pn0->topo_index) && pn0->consumers.size() == 1 &&
                is_pure_2d_func(*pn0) && sx0 <= 1 && sy0 <= 1 && !ef0.has_data_dependent_gather &&
                !ef0.is_downsample && !ef0.is_upsample) {
                rev_chain.push_back(cur);
                seen_chain.set(cur);
                info.inline_tail_idx = pn0->topo_index;
                cur = find_2d_stencil_predecessor(dag, *pn0, sg_mask);
            }
        }
    }
    while (sg_mask.test(cur) && !seen_chain.test(cur)) {
        seen_chain.set(cur);
        const FuncNode &cn = dag.nodes[cur];
        if (!is_pure_2d_func(cn) || cn.root_bounds[0].extent_est < 128 ||
            cn.root_bounds[1].extent_est < 128) {
            break;
        }
        rev_chain.push_back(cur);
        cur = find_2d_stencil_predecessor(dag, cn, sg_mask);
    }
    if (rev_chain.size() < 8) {
        return info;
    }
    info.chain.assign(rev_chain.rbegin(), rev_chain.rend());
    const FuncNode &head0 = dag.nodes[info.chain.front()];
    detail::for_each_direct_producer_id(dag, head0, [&](FuncId pid) {
        if (info.boundary_wrap_idx >= 0 || !sg_mask.test(pid)) {
            return;
        }
        const FuncNode *pn = dag.node_at(pid);
        if (pn && pn->consumers.size() == 1 && can_inline_func(*pn) && pn->stages.size() == 1 &&
            (pn->has_boundary_clamp_select ||
             is_pure_input_boundary_wrapper(dag, *pn, total_node_alu_ops(*pn), 64))) {
            info.boundary_wrap_idx = pn->topo_index;
        }
    });
    return info;
}

void decide_chunked_stencil_chain(const DecisionCursor &cursor, const Subgraph &sg) {
    const TacticContext &ctx = cursor.ctx;
    if (!ctx.hw_model.hierarchy.supports_task_rings() || sg.func_indices.size() < 8) {
        return;
    }
    const StencilChainInfo info = detect_linear_2d_stencil_chain(ctx.dag, sg);
    if (info.chain.size() < 8) {
        return;
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int p_cores = (std::max)(4, hw.core_topology.performance_cores > 0 ?
                                          hw.core_topology.performance_cores :
                                          hw.core_topology.effective_threads());
    const FuncNode &sink_node = ctx.dag.nodes[info.chain.back()];
    const int64_t min_tile_x =
        static_cast<int64_t>((std::max)(4, natural_vector_lanes(sink_node, hw))) * 8;
    std::vector<std::pair<int, int>> grid_shapes = {
        choose_balanced_tile_grid(p_cores, sink_node.root_bounds[0].extent_est,
                                  sink_node.root_bounds[1].extent_est, min_tile_x)};
    const auto double_grid =
        choose_balanced_tile_grid(p_cores * 2, sink_node.root_bounds[0].extent_est,
                                  sink_node.root_bounds[1].extent_est, min_tile_x);
    if (double_grid != grid_shapes.front()) {
        grid_shapes.push_back(double_grid);
    }
    const uint64_t l2_budget = tier_budget_bytes(ctx, MemoryTierId::L2);

    for (const auto &[gx, gy] : grid_shapes) {
        for (int chunk_size : {11, 8, 6}) {
            if (chunk_size >= static_cast<int>(info.chain.size())) {
                continue;
            }
            std::vector<EditOp> edits;
            std::set<std::string> mutated;
            int64_t saved_bytes = 0;

            detach_nested_to_root(cursor.base, info.chain, edits);
            auto maybe_inline_aux = [&](int aux_idx) {
                if (aux_idx >= 0) {
                    if (cursor.base.funcs[aux_idx].placement != PlacementKind::ComputeInline) {
                        edits.push_back(PlaceInlineOp{aux_idx});
                    }
                    mutated.insert(ctx.dag.nodes[aux_idx].name);
                }
            };
            maybe_inline_aux(info.inline_tail_idx);
            maybe_inline_aux(info.boundary_wrap_idx);

            bool valid_plan = true;
            for (int j = static_cast<int>(info.chain.size()) - 1; j >= 0 && valid_plan;
                 j -= chunk_size) {
                const int head_idx = info.chain[j];
                const FuncNode &hnode = ctx.dag.nodes[head_idx];
                const FuncScheduleSpec *hspec = cursor.spec_for(hnode);
                if (!hspec || hspec->has_lock(ScheduleLock::Placement) ||
                    hspec->has_lock(ScheduleLock::Stages)) {
                    valid_plan = false;
                    break;
                }
                if (hspec->placement != PlacementKind::ComputeRoot) {
                    edits.push_back(PlaceRootOp{head_idx, /*keep_loops=*/true});
                }
                const int vec = (std::max)(4, natural_vector_lanes(hnode, hw));
                const int raw_tx =
                    static_cast<int>((hnode.root_bounds[0].extent_est + gx - 1) / gx);
                const int tx = (std::max)(vec * 2, ((raw_tx + vec - 1) / vec) * vec);
                const int ty =
                    (std::max)(64,
                               static_cast<int>((hnode.root_bounds[1].extent_est + gy - 1) / gy));

                StageScheduleSpec hst;
                hst.stage_index = 0;
                hst.splits.push_back({hnode.root_bounds[0].var, "pg_ch_xo", "pg_ch_xt", tx,
                                      TailStrategy::ShiftInwards, false});
                hst.splits.push_back(
                    {"pg_ch_xt", "pg_ch_xti", "pg_ch_xi", vec,
                     hnode.round_up_safe ? TailStrategy::RoundUp : TailStrategy::ShiftInwards,
                     false});
                hst.splits.push_back({hnode.root_bounds[1].var, "pg_ch_yo", "pg_ch_yi", ty,
                                      TailStrategy::ShiftInwards, false});
                hst.fuses.push_back({"pg_ch_xo", "pg_ch_yo", "pg_ch_par"});
                hst.reorder_vars = {"pg_ch_xi", "pg_ch_xti", "pg_ch_yi", "pg_ch_par"};
                hst.bindings = {{"pg_ch_xi", LoopAnnotation::Vectorize, false},
                                {"pg_ch_par", LoopAnnotation::Parallel, false}};
                edits.push_back(SetStagePlanOp{head_idx, std::move(hst), tx, ty});
                edits.push_back(SetNeverPartitionOp{head_idx, true});
                mutated.insert(hnode.name);

                const int lo = (std::max)(0, j - chunk_size + 1);
                uint64_t chunk_l2_bytes = 0;
                for (int i = j - 1; i >= lo; --i) {
                    const int p_idx = info.chain[i];
                    const FuncNode &pnode = ctx.dag.nodes[p_idx];
                    const FuncScheduleSpec *ps = cursor.spec_for(pnode);
                    if (!ps || ps->has_lock(ScheduleLock::Placement) ||
                        ps->has_lock(ScheduleLock::Stages)) {
                        valid_plan = false;
                        break;
                    }
                    const int64_t span_y =
                        (std::max<int64_t>)(2, max_outgoing_stencil_span(ctx.dag, pnode, 1));
                    int fold_f = 2;
                    while (fold_f < span_y + 1 && fold_f < ctx.tuning.tactics.max_sliding_fold) {
                        fold_f *= 2;
                    }
                    const uint64_t est_ring =
                        static_cast<uint64_t>(tx + static_cast<int>(span_y) * (j - i)) *
                        static_cast<uint64_t>(fold_f) *
                        static_cast<uint64_t>((std::max)(1, pnode.bytes_per_point));
                    if (chunk_l2_bytes + est_ring > l2_budget * 2) {
                        valid_plan = false;
                        break;
                    }
                    edits.push_back(make_sliding_op(p_idx, hnode.name, "pg_ch_par", "pg_ch_yi"));

                    const int p_vec = (std::max)(4, natural_vector_lanes(pnode, hw));
                    StageScheduleSpec pst;
                    pst.stage_index = 0;
                    pst.splits.push_back({pnode.root_bounds[0].var, "pg_chp_xo", "pg_chp_xi", p_vec,
                                          TailStrategy::ShiftInwards, false});
                    pst.reorder_vars = {"pg_chp_xi", "pg_chp_xo", pnode.root_bounds[1].var};
                    pst.bindings.push_back({"pg_chp_xi", LoopAnnotation::Vectorize, false});
                    edits.push_back(SetStagePlanOp{p_idx, std::move(pst)});
                    edits.push_back(SetNeverPartitionOp{p_idx, true});

                    chunk_l2_bytes += est_ring;
                    saved_bytes += (std::max)(int64_t{64}, pnode.estimated_root_bytes);
                    mutated.insert(pnode.name);
                }
            }
            if (valid_plan && !edits.empty()) {
                cursor.emit("FuseSubgraph:ChunkedChain", sink_node, sg.id,
                            materialization_delta_ns(ctx, saved_bytes, 1.0),
                            "partitioned " + std::to_string(info.chain.size()) +
                                "-stage 2D stencil chain into " + std::to_string(chunk_size) +
                                "-stage L2 sliding-window chunks over " + std::to_string(gx) + "x" +
                                std::to_string(gy) + " coarse parallel tiles",
                            std::move(edits), /*clear_compute_with=*/false,
                            ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
                            std::move(mutated));
            }
        }
    }
}

void decide_cascaded_chain(const DecisionCursor &cursor, const Subgraph &sg,
                           const FuncNode &sink_node) {
    const TacticContext &ctx = cursor.ctx;
    if (sg.func_indices.size() < 3) {
        return;
    }
    ScheduleTree chain_cand = cursor.base;
    if (!sweep_subgraph_lattice(ctx, sg, FusionDepth::SlidingRing, /*allow_inline=*/true,
                                chain_cand)) {
        return;
    }
    const uint64_t cascade_cap = (std::min)(tier_budget_bytes(ctx, MemoryTierId::L1D) / 2,
                                            tier_budget_bytes(ctx, MemoryTierId::CPUStack));
    FuncBitSet chain_anchored = compute_anchored_func_mask(ctx.dag, chain_cand);
    std::set<std::string> cascaded;
    for (int fi : sg.func_indices) {
        if (fi < 0 || static_cast<size_t>(fi) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &pnode = ctx.dag.nodes[fi];
        FuncScheduleSpec &ps = chain_cand.funcs[fi];
        if (pnode.is_output || is_extern_func(pnode) ||
            (ps.placement != PlacementKind::ComputeAt &&
             ps.placement != PlacementKind::StoreAtComputeAt) ||
            ps.has_lock(ScheduleLock::Placement) || !ps.stagings.empty() ||
            chain_anchored.test(fi) || any_outgoing_edge_has_gather(ctx.dag, pnode)) {
            continue;
        }
        const auto rs = collect_effective_read_sites(ctx.dag, chain_cand, fi);
        if (rs.size() != 1) {
            continue;
        }
        const int m_idx = rs[0].first;
        if (m_idx < 0 || m_idx == fi || static_cast<size_t>(m_idx) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &mnode = ctx.dag.nodes[m_idx];
        const FuncScheduleSpec &ms = chain_cand.funcs[m_idx];
        if (mnode.stages.size() != 1 || !ms.stagings.empty() ||
            (ms.placement != PlacementKind::ComputeAt &&
             ms.placement != PlacementKind::StoreAtComputeAt) ||
            ms.stages.empty() || ms.compute_at_func == pnode.name) {
            continue;
        }
        const SimulatedStage msim = simulate_stage_loops(mnode, ctx.trace, ms.stages[0]);
        std::string m_inner;
        for (const SimulatedLoop &sl : msim.inner_to_outer) {
            if (msim.valid && !sl.is_rvar && sl.annotation == LoopAnnotation::Serial) {
                m_inner = sl.var;
                break;
            }
        }
        if (m_inner.empty()) {
            continue;
        }
        std::vector<int64_t> pbox;
        uint64_t pbytes = 0;
        if (compute_producer_box_at_loop(ctx, pnode, mnode, ms.stages[0], m_inner, pbox, pbytes) &&
            pbytes > 0 && pbytes <= cascade_cap &&
            place_compute_at(chain_cand, ctx.dag, fi, mnode.name, m_inner, MemoryType::Stack,
                             /*hoist_storage=*/false)) {
            chain_cand.funcs[fi].async_producer = false;
            retile_attached(chain_cand.funcs[fi], pnode, ctx, FusionDepth::InnerSubtileComputeAt);
            chain_anchored = compute_anchored_func_mask(ctx.dag, chain_cand);
            cascaded.insert(pnode.name);
            cascaded.insert(mnode.name);
        }
    }
    if (!cascaded.empty()) {
        std::vector<EditOp> edits = diff_tree_to_edits(cursor.base, chain_cand);
        if (!edits.empty()) {
            cursor.emit(
                "FuseSubgraph:CascadedChain", sink_node, sg.id,
                subgraph_eliminated_root_delta_ns(ctx, cursor.base, chain_cand, sg),
                "cascaded single-consumer producers into intermediate inner loops in L1/Stack",
                std::move(edits), /*clear_compute_with=*/false,
                ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
                std::move(cascaded));
        }
    }
}

std::vector<int> collect_linear_iterative_chain(const FuncGraphInfo &dag, const Subgraph &sg,
                                                int &max_edge_sites_out,
                                                int64_t &full_inlined_ops_out,
                                                bool &has_nontrivial_edge_out) {
    max_edge_sites_out = 1;
    full_inlined_ops_out = 0;
    has_nontrivial_edge_out = false;

    if (sg.func_indices.empty()) {
        return {};
    }
    FuncBitSet sg_mask(dag.nodes.size());
    for (int fi : sg.func_indices) {
        sg_mask.set(fi);
    }
    int cur = sg.func_indices.back();
    std::vector<int> rev_chain;
    FuncBitSet seen(dag.nodes.size());
    std::vector<int> rev_edge_mults;

    while (sg_mask.test(cur) && !seen.test(cur)) {
        seen.set(cur);
        const FuncNode &cn = dag.nodes[cur];
        if (is_extern_func(cn) || cn.stages.size() != 1 || !cn.stages[0].is_pure ||
            !cn.stages[0].rvars.empty() || cn.root_bounds.empty() || cn.root_bounds.size() > 4) {
            break;
        }
        rev_chain.push_back(cur);

        int next_p = -1;
        int best_sites = 1;
        bool edge_nontrivial = false;
        for (const EdgeFootprint &ef : cn.incoming_edges) {
            if (ef.has_data_dependent_gather) {
                continue;
            }
            const FuncNode *pn = edge_producer_node(dag, ef);
            if (!pn || !sg_mask.test(pn->topo_index) || pn->is_output || pn->is_structural_cut ||
                is_extern_func(*pn) || (pn->is_wrapper && pn->producers.empty()) ||
                pn->consumers.size() != 1 || pn->stages.size() != 1 || !pn->stages[0].is_pure ||
                !pn->stages[0].rvars.empty() || pn->root_bounds.size() != cn.root_bounds.size()) {
                continue;
            }
            next_p = pn->topo_index;
            best_sites = (std::max)(1, ef.call_site_count);
            edge_nontrivial =
                (ef.call_site_count >= 2 || !ef.is_pointwise || ef.is_upsample || ef.is_downsample);
            break;
        }
        if (next_p < 0) {
            break;
        }
        max_edge_sites_out = (std::max)(max_edge_sites_out, best_sites);
        has_nontrivial_edge_out = has_nontrivial_edge_out || edge_nontrivial;
        rev_edge_mults.push_back(best_sites);
        cur = next_p;
    }

    if (rev_chain.size() < 3) {
        return {};
    }
    std::vector<int> chain(rev_chain.rbegin(), rev_chain.rend());
    std::vector<int> edge_mults(rev_edge_mults.rbegin(), rev_edge_mults.rend());
    constexpr int64_t kHalfMaxI64 = std::numeric_limits<int64_t>::max() / 2;
    int64_t acc_ops = (std::max<int64_t>)(1, total_node_alu_ops(dag.nodes[chain[0]]));
    for (size_t i = 1; i < chain.size(); ++i) {
        const int64_t step_ops =
            (std::min)(kHalfMaxI64,
                       (std::max<int64_t>)(1, total_node_alu_ops(dag.nodes[chain[i]])));
        const int64_t mult = (i - 1 < edge_mults.size()) ? edge_mults[i - 1] : 1;
        acc_ops = (std::min)(kHalfMaxI64, step_ops + saturating_mul_i64_half_max(mult, acc_ops));
    }
    full_inlined_ops_out = acc_ops;
    return chain;
}

std::vector<BoundExtentSpec> build_stack_tile_bounds(const FuncNode &pnode,
                                                     const std::vector<int64_t> &pbox) {
    std::vector<BoundExtentSpec> bounds;
    const std::vector<std::string> pargs = get_pure_storage_args(pnode);
    for (size_t d = 0; d < pargs.size() && d < pbox.size() && d < pnode.root_bounds.size(); ++d) {
        if (pbox[d] >= 1 &&
            (!pnode.root_bounds[d].is_constant || pbox[d] < pnode.root_bounds[d].extent_est)) {
            bounds.push_back(
                BoundExtentSpec{pargs[d], static_cast<int>(pbox[d]), /*storage_only=*/true});
        }
    }
    return bounds;
}

void append_stack_tile_bounds(const FuncNode &pnode, const std::vector<int64_t> &pbox,
                              bool force_dim0_fallback, std::vector<EditOp> &edits) {
    std::vector<BoundExtentSpec> sbounds = build_stack_tile_bounds(pnode, pbox);
    if (force_dim0_fallback && sbounds.empty() && !pnode.root_bounds.empty() && !pbox.empty()) {
        const std::vector<std::string> pargs = get_pure_storage_args(pnode);
        if (!pargs.empty() && pbox[0] >= 1) {
            sbounds.push_back(
                BoundExtentSpec{pargs[0], static_cast<int>(pbox[0]), /*storage_only=*/true});
        }
    }
    if (!sbounds.empty()) {
        edits.push_back(make_bounds_op(pnode.topo_index, std::move(sbounds)));
    }
}

bool try_advance_inline_horizon(const FuncNode &cons_n, const FuncNode &pnode, int hops_in_seg,
                                int64_t max_ast, bool require_single_site, int64_t &seg_ast) {
    int edge_m = 1;
    for (const EdgeFootprint &ef : cons_n.incoming_edges) {
        if (ef.producer_name == pnode.name) {
            edge_m = (std::max)(edge_m, ef.call_site_count);
        }
    }
    const int64_t p_alu = (std::max<int64_t>)(1, total_node_alu_ops(pnode));
    const int64_t cand_ast = (std::min)(std::numeric_limits<int64_t>::max() / 2,
                                        seg_ast + saturating_mul_i64_half_max(edge_m, p_alu));
    if (hops_in_seg == 1) {
        if (cand_ast > (std::max<int64_t>)(128, max_ast * 2)) {
            return false;
        }
    } else if ((require_single_site && edge_m >= 2) || cand_ast > max_ast) {
        return false;
    }
    seg_ast = cand_ast;
    return true;
}

void decide_khop_chain_horizon(const DecisionCursor &cursor, const Subgraph &sg,
                               const FuncNode &sink_node) {
    const TacticContext &ctx = cursor.ctx;
    int max_sites = 1;
    int64_t full_inlined_ops = 0;
    bool has_nontrivial_edge = false;
    const std::vector<int> chain = collect_linear_iterative_chain(
        ctx.dag, sg, max_sites, full_inlined_ops, has_nontrivial_edge);
    if (chain.size() < 3) {
        return;
    }
    const int64_t max_ast = (std::max)(16, ctx.tuning.grammar.max_inlined_ast_ops);
    if (full_inlined_ops <= max_ast && !(has_nontrivial_edge && chain.size() >= 4)) {
        return;
    }

    const bool has_simt = ctx.hw_model.hierarchy.has_simt_workgroups();
    std::vector<EditOp> edits;
    std::set<std::string> mutated;
    int64_t saved_bytes = 0;
    int num_cuts = 0;
    int num_fused = 0;
    detach_nested_to_root(cursor.base, chain, edits);

    if (has_simt) {
        for (int j = static_cast<int>(chain.size()) - 1; j >= 0;) {
            const int head_idx = chain[j];
            const FuncNode &hnode = ctx.dag.nodes[head_idx];
            const FuncScheduleSpec *hspec = cursor.spec_for(hnode);
            if (!hspec || (!hnode.is_output && hspec->has_lock(ScheduleLock::Placement)) ||
                hspec->has_lock(ScheduleLock::Stages)) {
                return;
            }
            if (hspec->placement != PlacementKind::ComputeRoot || hspec->stages.empty()) {
                edits.push_back(PlaceRootOp{head_idx, /*keep_loops=*/false});
            }
            edits.push_back(SetNeverPartitionOp{head_idx, true});
            mutated.insert(hnode.name);
            ++num_cuts;

            int64_t seg_ast = (std::max<int64_t>)(1, total_node_alu_ops(hnode));
            int i = j - 1;
            for (; i >= 0; --i) {
                const int p_idx = chain[i];
                const FuncNode &pnode = ctx.dag.nodes[p_idx];
                const FuncScheduleSpec *pspec = cursor.spec_for(pnode);
                if (!pspec || pspec->has_lock(ScheduleLock::Placement) || !can_inline_func(pnode) ||
                    !try_advance_inline_horizon(ctx.dag.nodes[chain[i + 1]], pnode, j - i, max_ast,
                                                /*require_single_site=*/true, seg_ast)) {
                    break;
                }
                edits.push_back(PlaceInlineOp{p_idx});
                mutated.insert(pnode.name);
                saved_bytes += (std::max)(int64_t{64}, pnode.estimated_root_bytes);
                ++num_fused;
            }
            j = i;
        }
        if (num_fused > 0 && !edits.empty()) {
            cursor.emit("FuseSubgraph:CascadedChain", sink_node, sg.id,
                        materialization_delta_ns(ctx, saved_bytes, 1.0),
                        "cut " + std::to_string(chain.size()) +
                            "-stage iterative/butterfly chain into " + std::to_string(num_cuts) +
                            " radix/horizon GPU kernels",
                        std::move(edits), /*clear_compute_with=*/false,
                        ScheduleLock::Placement | ScheduleLock::Stages, std::move(mutated));
        }
        return;
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    const int eff_threads = (std::max)(2, hw.core_topology.effective_threads());

    for (int j = static_cast<int>(chain.size()) - 1; j >= 0;) {
        const int head_idx = chain[j];
        const FuncNode &hnode = ctx.dag.nodes[head_idx];
        const FuncScheduleSpec *hspec = cursor.spec_for(hnode);
        if (!hspec || (!hnode.is_output && hspec->has_lock(ScheduleLock::Placement)) ||
            hspec->has_lock(ScheduleLock::Stages)) {
            return;
        }
        if (hspec->placement != PlacementKind::ComputeRoot) {
            edits.push_back(PlaceRootOp{head_idx, /*keep_loops=*/true});
        }

        const int vec = (std::max)(2, natural_vector_lanes(hnode, hw));
        const int bpp = (std::max)(1, hnode.bytes_per_point);
        const int64_t ext0 = (std::max<int64_t>)(1, hnode.root_bounds[0].extent_est);
        StageScheduleSpec hst;
        hst.stage_index = 0;
        std::string par_var;
        std::vector<int64_t> strip_box(hnode.root_bounds.size(), 1);
        auto emit_kh_x_split = [&](int sub_tx) {
            if (sub_tx > 0) {
                hst.splits.push_back({hnode.root_bounds[0].var, "pg_kh_xo", "pg_kh_xt", sub_tx,
                                      TailStrategy::GuardWithIf, false});
                hst.splits.push_back(
                    {"pg_kh_xt", "pg_kh_xti", "pg_kh_xi", vec, TailStrategy::GuardWithIf, false});
                hst.bindings.push_back({"pg_kh_xi", LoopAnnotation::Vectorize, false});
                hst.reorder_vars = {"pg_kh_xi", "pg_kh_xti"};
                strip_box[0] = sub_tx;
            } else if (ext0 >= vec) {
                hst.splits.push_back({hnode.root_bounds[0].var, "pg_kh_xo", "pg_kh_xi", vec,
                                      TailStrategy::GuardWithIf, false});
                hst.bindings.push_back({"pg_kh_xi", LoopAnnotation::Vectorize, false});
                hst.reorder_vars = {"pg_kh_xi", "pg_kh_xo"};
                strip_box[0] = ext0;
            } else {
                strip_box[0] = ext0;
            }
        };

        if (hnode.root_bounds.size() == 1) {
            const int64_t max_pts_stack =
                static_cast<int64_t>(stack_budget / static_cast<uint64_t>(bpp * 3));
            const int64_t target_strip = std::clamp<int64_t>(
                (std::min)(max_pts_stack, (ext0 + eff_threads - 1) / eff_threads),
                static_cast<int64_t>(vec) * 2,
                (std::max<int64_t>)(static_cast<int64_t>(vec) * 2, ext0 / 2));
            const int strip_x = static_cast<int>(((target_strip + vec - 1) / vec) * vec);
            const bool do_sub =
                ext0 >= static_cast<int64_t>(strip_x) * 2 && ctx.hw_model.caps.supports_cpu_threads;
            emit_kh_x_split(do_sub ? strip_x : 0);
            if (do_sub) {
                hst.reorder_vars.push_back("pg_kh_xo");
                hst.bindings.push_back({"pg_kh_xo", LoopAnnotation::Parallel, false});
                par_var = "pg_kh_xo";
            }
        } else {
            const int64_t ext1 = (std::max<int64_t>)(1, hnode.root_bounds[1].extent_est);
            const uint64_t row_bytes = static_cast<uint64_t>(ext0) * static_cast<uint64_t>(bpp);
            const bool subtile_x =
                (row_bytes * 2 > stack_budget && ext0 >= static_cast<int64_t>(vec) * 4);
            int sub_tx = 0;
            if (subtile_x) {
                const int raw_tx = static_cast<int>(
                    (std::max<uint64_t>)(static_cast<uint64_t>(vec) * 2,
                                         stack_budget / static_cast<uint64_t>(bpp * 8)));
                sub_tx = (std::min)(static_cast<int>(ext0 / 2), ((raw_tx + vec - 1) / vec) * vec);
            }
            emit_kh_x_split(sub_tx);
            if (hst.reorder_vars.empty()) {
                hst.reorder_vars = {hnode.root_bounds[0].var};
            }

            const uint64_t strip_row_bytes =
                static_cast<uint64_t>(strip_box[0]) * static_cast<uint64_t>(bpp);
            const int max_ty = static_cast<int>(
                (std::clamp<uint64_t>)(stack_budget / (std::max<uint64_t>)(1, strip_row_bytes * 3),
                                       1, 32));
            const int ty = static_cast<int>(std::clamp<int64_t>(
                (std::min<int64_t>)(max_ty, (ext1 + eff_threads - 1) / eff_threads), 1, ext1));

            std::vector<std::string> non_unit_outer;
            std::vector<std::string> unit_outer;
            if (subtile_x) {
                non_unit_outer.push_back("pg_kh_xo");
            }
            if (ty >= 2 && ext1 > ty) {
                hst.splits.push_back({hnode.root_bounds[1].var, "pg_kh_yo", "pg_kh_yi", ty,
                                      TailStrategy::GuardWithIf, false});
                hst.reorder_vars.push_back("pg_kh_yi");
                non_unit_outer.push_back("pg_kh_yo");
                strip_box[1] = ty;
            } else {
                (ext1 > 1 ? non_unit_outer : unit_outer).push_back(hnode.root_bounds[1].var);
                strip_box[1] = 1;
            }
            for (size_t d = 2; d < hnode.root_bounds.size(); ++d) {
                (hnode.root_bounds[d].extent_est > 1 ? non_unit_outer : unit_outer)
                    .push_back(hnode.root_bounds[d].var);
                strip_box[d] = 1;
            }
            hst.reorder_vars.insert(hst.reorder_vars.end(), non_unit_outer.begin(),
                                    non_unit_outer.end());
            hst.reorder_vars.insert(hst.reorder_vars.end(), unit_outer.begin(), unit_outer.end());
            if (!non_unit_outer.empty()) {
                std::string cur_par = non_unit_outer[0];
                for (size_t k = 1; k < non_unit_outer.size(); ++k) {
                    const std::string fused_name = (k + 1 == non_unit_outer.size()) ?
                                                       "pg_kh_par" :
                                                       ("pg_kh_p" + std::to_string(k));
                    hst.fuses.push_back({cur_par, non_unit_outer[k], fused_name});
                    cur_par = fused_name;
                }
                par_var = cur_par;
                if (ctx.hw_model.caps.supports_cpu_threads) {
                    hst.bindings.push_back({par_var, LoopAnnotation::Parallel, false});
                }
            }
        }

        if (!hst.splits.empty() || !hst.bindings.empty()) {
            edits.push_back(
                SetStagePlanOp{head_idx, std::move(hst), static_cast<int>(strip_box[0]),
                               strip_box.size() >= 2 ? static_cast<int>(strip_box[1]) : 1});
            edits.push_back(SetNeverPartitionOp{head_idx, true});
        }
        mutated.insert(hnode.name);
        ++num_cuts;

        uint64_t used_stack = 0;
        int64_t seg_ast = (std::max<int64_t>)(1, total_node_alu_ops(hnode));
        int i = j - 1;
        for (; i >= 0; --i) {
            const int p_idx = chain[i];
            const FuncNode &pnode = ctx.dag.nodes[p_idx];
            const FuncScheduleSpec *pspec = cursor.spec_for(pnode);
            if (!pspec || pspec->has_lock(ScheduleLock::Placement) ||
                pspec->has_lock(ScheduleLock::Stages)) {
                break;
            }

            if (!par_var.empty()) {
                const std::vector<int64_t> pbox =
                    compute_exact_producer_box_extents(ctx.dag, pnode, hnode, strip_box);
                const uint64_t pbytes = compute_box_bytes(pnode, pbox);
                const uint64_t root_b =
                    static_cast<uint64_t>((std::max<int64_t>)(1, pnode.estimated_root_bytes));
                if (pbytes > 0 && pbytes < root_b && used_stack + pbytes <= stack_budget &&
                    !pspec->has_lock(ScheduleLock::Storage)) {
                    edits.push_back(make_compute_at_op(
                        p_idx, hnode.name, par_var, MemoryType::Stack, /*hoist_storage=*/false,
                        /*retile_after=*/true, /*retile_gpu_shared=*/false,
                        FusionDepth::OuterTileComputeAt, pbox));
                    append_stack_tile_bounds(pnode, pbox, /*force_dim0_fallback=*/false, edits);
                    used_stack += pbytes;
                    saved_bytes += (std::max)(int64_t{64}, pnode.estimated_root_bytes);
                    mutated.insert(pnode.name);
                    ++num_fused;
                    continue;
                }
            }

            if (!can_inline_func(pnode) || used_stack > 0 ||
                !try_advance_inline_horizon(ctx.dag.nodes[chain[i + 1]], pnode, j - i, max_ast,
                                            /*require_single_site=*/false, seg_ast)) {
                break;
            }
            edits.push_back(PlaceInlineOp{p_idx});
            saved_bytes += (std::max)(int64_t{64}, pnode.estimated_root_bytes);
            mutated.insert(pnode.name);
            ++num_fused;
        }
        j = i;
    }

    if (num_fused > 0 && !edits.empty()) {
        cursor.emit("FuseSubgraph:CascadedChain", sink_node, sg.id,
                    materialization_delta_ns(ctx, saved_bytes, 1.0),
                    "cut " + std::to_string(chain.size()) +
                        "-stage iterative/butterfly chain into " + std::to_string(num_cuts) +
                        " capacity-bounded Stack/AST chunks",
                    std::move(edits), /*clear_compute_with=*/false,
                    ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
                    std::move(mutated));
    }
}

StageScheduleSpec remap_stage_pure_args(const StageScheduleSpec &src,
                                        const std::vector<std::string> &src_args,
                                        const std::vector<std::string> &dst_args) {
    if (src_args == dst_args || src_args.size() != dst_args.size()) {
        return src;
    }
    std::map<std::string, std::string> vmap;
    for (size_t d = 0; d < src_args.size(); ++d) {
        if (src_args[d] != dst_args[d]) {
            vmap[src_args[d]] = dst_args[d];
        }
    }
    auto map_v = [&](std::string &v) {
        if (auto it = vmap.find(v); it != vmap.end()) {
            v = it->second;
        }
    };
    StageScheduleSpec out = src;
    for (SplitDirective &sp : out.splits) {
        if (!sp.is_rvar) {
            map_v(sp.old_var);
        }
    }
    for (FuseDirective &fu : out.fuses) {
        map_v(fu.var1);
        map_v(fu.var2);
    }
    for (std::string &rv : out.reorder_vars) {
        map_v(rv);
    }
    for (LoopBinding &lb : out.bindings) {
        if (!lb.is_rvar) {
            map_v(lb.var);
        }
    }
    return out;
}

void decide_multi_output_compute_with(const DecisionCursor &cursor) {
    const TacticContext &ctx = cursor.ctx;
    const int max_peers = ctx.tuning.tactics.max_output_compute_with_peers;
    if (max_peers < 2) {
        return;
    }
    const bool has_simt = ctx.hw_model.hierarchy.has_simt_workgroups();

    std::vector<int> root_outputs;
    for (const FuncNode &node : ctx.dag.nodes) {
        const FuncScheduleSpec *sp = cursor.spec_for(node);
        if (node.is_output && !is_extern_func(node) && !node.is_wrapper &&
            num_func_stages(node) == 1 && node.stages.size() == 1 && node.stages[0].is_pure &&
            !node.has_user_specializations && !node.root_bounds.empty() && sp != nullptr &&
            sp->placement == PlacementKind::ComputeRoot && !sp->async_producer &&
            sp->stagings.empty() && !sp->has_lock(ScheduleLock::Placement) &&
            !sp->has_lock(ScheduleLock::Stages) && sp->compute_with_func.empty() &&
            sp->stages.size() == 1 && !cursor.has_attached_producers(node)) {
            root_outputs.push_back(node.topo_index);
        }
    }
    if (root_outputs.size() < 2) {
        return;
    }

    FuncBitSet grouped(ctx.dag.nodes.size());
    for (size_t i = 0; i < root_outputs.size(); ++i) {
        const int first_idx = root_outputs[i];
        if (grouped.test(first_idx)) {
            continue;
        }
        const FuncNode &first_node = ctx.dag.nodes[first_idx];
        std::vector<int> group = {first_idx};

        for (size_t j = i + 1;
             j < root_outputs.size() && static_cast<int>(group.size()) < max_peers; ++j) {
            const int cand_idx = root_outputs[j];
            if (grouped.test(cand_idx)) {
                continue;
            }
            const FuncNode &cand_node = ctx.dag.nodes[cand_idx];
            if (cand_node.root_bounds.size() != first_node.root_bounds.size()) {
                continue;
            }
            bool bounds_match = true;
            for (size_t d = 0; d < cand_node.root_bounds.size(); ++d) {
                if (cand_node.root_bounds[d].is_constant != first_node.root_bounds[d].is_constant ||
                    cand_node.root_bounds[d].extent_est != first_node.root_bounds[d].extent_est) {
                    bounds_match = false;
                    break;
                }
            }
            if (!bounds_match) {
                continue;
            }
            bool dep_conflict = false;
            bool shares_prod = false;
            for (int gm : group) {
                if (has_directed_path(ctx.dag, gm, cand_idx) ||
                    has_directed_path(ctx.dag, cand_idx, gm)) {
                    dep_conflict = true;
                    break;
                }
                if (!shares_prod &&
                    (share_upstream_producer(ctx.dag, gm, cand_idx) ||
                     (ctx.dag.nodes[gm].producers.empty() && cand_node.producers.empty() &&
                      !ctx.dag.inferred_args.empty()))) {
                    shares_prod = true;
                }
            }
            if (!dep_conflict && shares_prod) {
                group.push_back(cand_idx);
            }
        }
        if (group.size() < 2) {
            continue;
        }
        if (ctx.target_subgraph_id >= 0 && std::none_of(group.begin(), group.end(), [&](int gi) {
                return ctx.dag.nodes[gi].subgraph_id == ctx.target_subgraph_id;
            })) {
            continue;
        }

        const int primary_idx = group.back();
        const FuncNode &primary_out = ctx.dag.nodes[primary_idx];
        const FuncScheduleSpec &primary_sp = cursor.base.funcs[primary_idx];
        const SimulatedStage sim =
            simulate_stage_loops(primary_out, ctx.trace, primary_sp.stages[0]);
        if (!sim.valid || sim.inner_to_outer.empty()) {
            continue;
        }

        size_t cw_pos = 0;
        if (sim.inner_to_outer.size() >= 2) {
            cw_pos = 1;
            if (!has_simt) {
                for (size_t k = 0; k < sim.inner_to_outer.size(); ++k) {
                    if (sim.inner_to_outer[k].annotation == LoopAnnotation::Vectorize &&
                        k + 1 < sim.inner_to_outer.size()) {
                        cw_pos = k + 1;
                    }
                }
            } else if (sim.inner_to_outer[0].annotation == LoopAnnotation::Vectorize ||
                       sim.inner_to_outer[0].annotation == LoopAnnotation::Unroll) {
                for (size_t k = 1; k < sim.inner_to_outer.size(); ++k) {
                    if (sim.inner_to_outer[k].annotation == LoopAnnotation::GPUThread ||
                        sim.inner_to_outer[k].annotation == LoopAnnotation::GPULane) {
                        cw_pos = k;
                        break;
                    }
                }
            }
        }
        const std::string cw_var = sim.inner_to_outer[cw_pos].var;
        const std::vector<std::string> prim_args = get_pure_storage_args(primary_out);

        std::vector<EditOp> out_edits;
        auto maybe_clear_specs = [&](int idx, const FuncScheduleSpec &sp) {
            if (!sp.stage_specializations.empty()) {
                out_edits.push_back(SpecializeFuncOp{idx, {}, /*replace=*/true});
            }
        };
        maybe_clear_specs(primary_idx, primary_sp);
        std::set<std::string> out_mut{primary_out.name};
        int64_t saved_io = 0;
        int peers_added = 1;

        for (int peer_idx : group) {
            if (peer_idx == primary_idx) {
                continue;
            }
            const FuncNode &peer = ctx.dag.nodes[peer_idx];
            const FuncScheduleSpec &peer_sp = cursor.base.funcs[peer_idx];
            StageScheduleSpec peer_st =
                remap_stage_pure_args(primary_sp.stages[0], prim_args, get_pure_storage_args(peer));
            const SimulatedStage peer_sim = simulate_stage_loops(peer, ctx.trace, peer_st);
            if (!peer_sim.valid || peer_sim.inner_to_outer.size() != sim.inner_to_outer.size()) {
                continue;
            }
            bool outer_loops_match = true;
            for (size_t k = cw_pos; k < sim.inner_to_outer.size(); ++k) {
                if (peer_sim.inner_to_outer[k].var != sim.inner_to_outer[k].var ||
                    peer_sim.inner_to_outer[k].annotation != sim.inner_to_outer[k].annotation ||
                    peer_sim.inner_to_outer[k].is_rvar != sim.inner_to_outer[k].is_rvar) {
                    outer_loops_match = false;
                    break;
                }
            }
            if (!outer_loops_match) {
                continue;
            }
            maybe_clear_specs(peer_idx, peer_sp);
            out_edits.push_back(SetStagePlanOp{peer_idx, std::move(peer_st), primary_sp.tile_x,
                                               primary_sp.tile_y, primary_sp.unroll_factor});
            out_edits.push_back(FuseSiblingsOp{peer_idx, primary_out.name, cw_var});
            out_mut.insert(peer.name);
            saved_io += (std::max)(int64_t{64}, peer.estimated_root_bytes);
            grouped.set(peer_idx);
            ++peers_added;
        }
        if (peers_added >= 2) {
            grouped.set(primary_idx);
            cursor.emit("FuseSubgraph:MultiOutputComputeWith", primary_out, primary_out.subgraph_id,
                        materialization_delta_ns(ctx, saved_io, 0.5),
                        "co-tiled and fused " + std::to_string(peers_added) +
                            " compatible root outputs via compute_with at " + primary_out.name +
                            "." + cw_var,
                        std::move(out_edits), /*clear_compute_with=*/false,
                        ScheduleLock::Placement | ScheduleLock::Stages, std::move(out_mut));
        }
    }
}

void decide_sibling_fusion(const DecisionCursor &cursor) {
    const TacticContext &ctx = cursor.ctx;
    const ExecutionHierarchy &hierarchy = ctx.hw_model.hierarchy;
    const bool has_simt = hierarchy.has_simt_workgroups();
    const uint64_t cap = tier_budget_bytes(ctx, hierarchy.fast_tile_tier);

    for (const Subgraph &sg : ctx.dag.subgraphs) {
        if (ctx.target_subgraph_id >= 0 && sg.id != ctx.target_subgraph_id) {
            continue;
        }
        ScheduleTree cand = cursor.base;
        try_apply_sibling_compute_with(cand, ctx.dag, ctx.trace, sg);
        std::vector<EditOp> cw_edits;
        std::set<std::string> mutated;
        const FuncNode *first_node = nullptr;
        int64_t shared_bytes = 0;

        for (size_t i = 0; i < cand.funcs.size(); ++i) {
            if (cand.funcs[i].compute_with_func != cursor.base.funcs[i].compute_with_func &&
                !cand.funcs[i].compute_with_func.empty()) {
                cw_edits.push_back(FuseSiblingsOp{
                    static_cast<int>(i), cand.funcs[i].compute_with_func,
                    cand.funcs[i].compute_with_var, cand.funcs[i].compute_with_align});
                mutated.insert(cand.funcs[i].func_name);
                mutated.insert(cand.funcs[i].compute_with_func);
                shared_bytes += (std::max)(int64_t{64}, ctx.dag.nodes[i].estimated_root_bytes);
                if (first_node == nullptr) {
                    first_node = &ctx.dag.nodes[i];
                }
            }
        }
        if (first_node == nullptr || cw_edits.empty()) {
            continue;
        }
        const double cw_delta = materialization_delta_ns(ctx, shared_bytes, 0.5);
        cursor.emit(
            "FuseSubgraph:FuseSiblings", *first_node, sg.id, cw_delta,
            "fused sibling producer loops via compute_with to share input reads in one pass",
            cw_edits, /*clear_compute_with=*/false, ScheduleLock::Placement, mutated);

        // Co-scheduled shared operand staging across the sibling group.
        std::map<std::string, std::vector<std::string>> sibling_groups;
        for (const FuncScheduleSpec &fs : cand.funcs) {
            if (!fs.compute_with_func.empty()) {
                auto &members = sibling_groups[fs.compute_with_func];
                if (members.empty()) {
                    members.push_back(fs.compute_with_func);
                }
                members.push_back(fs.func_name);
            }
        }
        for (const auto &[host_name, members] : sibling_groups) {
            if (members.size() < 2) {
                continue;
            }
            const FuncNode *hnode = cursor.node_by_name(host_name);
            const FuncScheduleSpec *hspec = hnode ? cand.spec_for(*hnode) : nullptr;
            std::string outer_anchor, inner_anchor;
            if (!hnode || !hspec || hspec->placement != PlacementKind::ComputeRoot ||
                hspec->stages.empty() ||
                !find_root_host_anchors(*hnode, ctx.trace, cand, has_simt, &outer_anchor,
                                        &inner_anchor)) {
                continue;
            }
            const std::string at_var =
                (!has_simt && !inner_anchor.empty()) ? inner_anchor : outer_anchor;
            const auto lfp = compute_loop_footprint(*hnode, ctx.trace, hspec->stages[0], at_var);
            if (at_var.empty() || !lfp.has_value()) {
                continue;
            }
            FuncBitSet member_mask(ctx.dag.nodes.size());
            for (const std::string &mname : members) {
                const FuncId mid = ctx.dag.find_node_index(mname);
                if (mid != kInvalidFuncId) {
                    member_mask.set(mid);
                }
            }
            std::vector<EditOp> staged_edits = cw_edits;
            std::set<std::string> staged_mut(members.begin(), members.end());
            int wrapped = 0;
            uint64_t staged_bytes = 0;
            for (const FuncNode &pnode : ctx.dag.nodes) {
                if (wrapped >= 2) {
                    break;
                }
                const FuncScheduleSpec *pspec = cand.spec_for(pnode);
                if (pnode.is_output || is_extern_func(pnode) ||
                    member_mask.test(pnode.topo_index) || !pspec ||
                    pspec->placement != PlacementKind::ComputeRoot ||
                    pspec->has_lock(ScheduleLock::Placement) ||
                    has_staging(*pspec, StagingKind::WrapEdge) ||
                    has_staging(*pspec, StagingKind::SplitCone)) {
                    continue;
                }
                std::vector<std::string> shared_consumers;
                detail::for_each_direct_consumer_id(ctx.dag, pnode, [&](FuncId cid) {
                    if (member_mask.test(cid)) {
                        if (const FuncNode *cn = ctx.dag.node_at(cid)) {
                            shared_consumers.push_back(cn->name);
                        }
                    }
                });
                if (shared_consumers.size() < 2) {
                    continue;
                }
                const std::vector<int64_t> pbox =
                    compute_exact_producer_box_extents(ctx.dag, pnode, *hnode, lfp->pure_box);
                const uint64_t pbytes = compute_box_bytes(pnode, pbox);
                if (pbytes == 0 || pbytes > cap) {
                    continue;
                }
                StagingSpec wrap =
                    build_edge_staging_spec(ctx, pnode, pspec->placement, *hnode, *hspec,
                                            std::move(shared_consumers), at_var, pbox, pbytes,
                                            hierarchy.fast_tile_memory_type());
                staged_edits.push_back(AddStagingOp{pnode.topo_index, std::move(wrap)});
                staged_mut.insert(pnode.name);
                staged_bytes += pbytes;
                ++wrapped;
            }
            if (wrapped > 0) {
                cursor.emit("FuseSubgraph:CoScheduledSiblingStaging", *hnode, sg.id,
                            cw_delta + tier_staging_delta_ns(ctx, staged_bytes,
                                                             static_cast<double>(members.size())),
                            "co-staged shared operand tile in " +
                                (hierarchy.has_shared_scratchpad() ? std::string("GPUShared") :
                                                                     std::string("Stack")) +
                                " across compute_with sibling group anchored at " + host_name +
                                "." + at_var,
                            std::move(staged_edits), /*clear_compute_with=*/false,
                            ScheduleLock::Placement | ScheduleLock::Storage, std::move(staged_mut));
            }
        }
    }

    // Multi-output root `compute_with` across compatible pipeline sinks (`Topology.SiblingSinks`).
    decide_multi_output_compute_with(cursor);
}

struct ConeFastTileFit {
    int internal_roots = 0;
    bool all_fast_ring = true;
    uint64_t total_ring_bytes = 0;
};

ConeFastTileFit evaluate_cone_fast_tile_fit(const TacticContext &ctx, const DecisionCursor &cursor,
                                            const Subgraph &sg, const FuncNode &sink_node,
                                            const FuncBitSet &cut_mask, const ScheduleTree &tree,
                                            uint64_t stack_budget, uint64_t l1_budget) {
    ConeFastTileFit fit;
    int materialized_internal = 0;
    for (int fi : sg.func_indices) {
        if (fi == sink_node.topo_index || fi < 0 ||
            static_cast<size_t>(fi) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &fn = ctx.dag.nodes[fi];
        if (fn.is_output || is_extern_func(fn) || (fn.is_wrapper && fn.producers.empty()) ||
            cut_mask.test(fi)) {
            continue;
        }
        const FuncScheduleSpec &fs = tree.funcs[fi];
        if (fs.placement == PlacementKind::ComputeRoot) {
            ++fit.internal_roots;
            fit.all_fast_ring = false;
            continue;
        }
        if (fs.placement == PlacementKind::ComputeInline) {
            continue;
        }
        ++materialized_internal;
        const FuncNode *hnode = cursor.node_by_name(fs.compute_at_func);
        const FuncScheduleSpec *hspec = hnode ? tree.spec_for(*hnode) : nullptr;
        const std::string store_var =
            (fs.placement == PlacementKind::StoreAtComputeAt && !fs.store_at_var.empty()) ?
                fs.store_at_var :
                fs.compute_at_var;
        uint64_t ring_bytes = 0;
        std::vector<int64_t> pbox;
        if (hnode && hspec && !hspec->stages.empty() && !store_var.empty() &&
            store_var != "__root" &&
            compute_producer_box_at_loop(ctx, fn, *hnode, hspec->stages[0], store_var, pbox,
                                         ring_bytes)) {
            if (fs.fold_storage.has_value() && fs.fold_storage->factor > 0) {
                for (size_t d = 0; d < fn.root_bounds.size() && d < pbox.size(); ++d) {
                    if (fn.root_bounds[d].var == fs.fold_storage->dim_var &&
                        pbox[d] > fs.fold_storage->factor) {
                        ring_bytes =
                            (ring_bytes * static_cast<uint64_t>(fs.fold_storage->factor) +
                             static_cast<uint64_t>(pbox[d]) - 1) /
                            static_cast<uint64_t>(pbox[d]);
                        break;
                    }
                }
            }
        } else {
            ring_bytes = fs.est_l2_bytes;
        }
        if (ring_bytes == 0 || ring_bytes > stack_budget) {
            fit.all_fast_ring = false;
        }
        fit.total_ring_bytes += ring_bytes;
    }
    if (materialized_internal == 0 || fit.total_ring_bytes > l1_budget) {
        fit.all_fast_ring = false;
    }
    return fit;
}

void decide_whole_cone_fast_tile_fusion(const DecisionCursor &cursor, const Subgraph &sg,
                                        const FuncNode &sink_node) {
    const TacticContext &ctx = cursor.ctx;
    const ExecutionHierarchy &hierarchy = ctx.hw_model.hierarchy;
    if (sg.func_indices.size() < 3 || sg.func_indices.size() > 16 ||
        sink_node.root_bounds.size() < 2 || is_extern_func(sink_node)) {
        return;
    }
    const FuncScheduleSpec *sink_orig = cursor.spec_for(sink_node);
    if (!sink_orig || sink_orig->placement != PlacementKind::ComputeRoot ||
        sink_orig->has_lock(ScheduleLock::Stages) ||
        sink_orig->has_lock(ScheduleLock::SplitFactors)) {
        return;
    }

    FuncBitSet sg_mask(ctx.dag.nodes.size());
    for (int fi : sg.func_indices) {
        if (fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size()) {
            sg_mask.set(fi);
        }
    }
    for (int fi : sg.func_indices) {
        const FuncNode *fn = ctx.dag.node_at(fi);
        if (!fn) {
            continue;
        }
        for (const EdgeFootprint &ef : fn->incoming_edges) {
            if (ef.producer_idx != kInvalidFuncId && sg_mask.test(ef.producer_idx) &&
                (ef.is_upsample || ef.is_downsample || ef.has_data_dependent_gather)) {
                return;
            }
        }
    }

    FuncBitSet cut_mask(ctx.dag.nodes.size());
    for (int ci : sg.root_cut_func_indices) {
        cut_mask.set(ci);
    }

    auto prepare_cone_scratch = [&](const ScopeTilePlan &plan) {
        ScheduleTree scratch = cursor.base;
        for (int fi : sg.func_indices) {
            if (fi == sink_node.topo_index || fi < 0 ||
                static_cast<size_t>(fi) >= ctx.dag.nodes.size()) {
                continue;
            }
            const FuncNode &fn = ctx.dag.nodes[fi];
            if (!fn.is_output && !is_extern_func(fn) && !cut_mask.test(fi) &&
                !scratch.funcs[fi].has_lock(ScheduleLock::Placement) &&
                is_nested_placement(scratch.funcs[fi].placement)) {
                place_root(scratch, ctx.dag, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                           ctx.tuning.grammar, fi);
            }
        }
        apply_stage_schedules(scratch.funcs[sink_node.topo_index], sink_node, ctx.trace, ctx.target,
                              ctx.hw_model, plan, ctx.tuning.grammar);
        return scratch;
    };

    if (hierarchy.supports_task_rings()) {
        const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
        const uint64_t l1_budget = tier_budget_bytes(ctx, MemoryTierId::L1D);
        int num_cone_funcs = 0;
        int bpp = (std::max)(1, sink_node.bytes_per_point);
        for (int fi : sg.func_indices) {
            if (fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size()) {
                const FuncNode &fn = ctx.dag.nodes[fi];
                if (!is_extern_func(fn) && !(fn.is_wrapper && fn.producers.empty())) {
                    ++num_cone_funcs;
                    bpp = (std::max)(bpp, fn.bytes_per_point);
                }
            }
        }
        if (num_cone_funcs < 3) {
            return;
        }
        const int64_t W = sink_node.root_bounds[0].extent_est;
        const int64_t H = sink_node.root_bounds[1].extent_est;
        const int nat_lanes =
            (std::max)(2, natural_vector_lanes(sink_node, ctx.hw_model.raw_profile));
        const int align_q = 2 * nat_lanes;
        if (W < static_cast<int64_t>(align_q) * 4 || H < 32) {
            return;
        }
        const uint64_t denom =
            static_cast<uint64_t>(num_cone_funcs) * 4ULL * static_cast<uint64_t>(bpp);
        const int half_l1_tx = static_cast<int>((l1_budget / 2) / (std::max<uint64_t>)(1, denom));
        const int full_l1_tx = static_cast<int>(
            (std::min)(l1_budget, stack_budget * static_cast<uint64_t>(num_cone_funcs - 1)) /
            (std::max<uint64_t>)(1, denom));

        std::vector<int> tx_cands;
        auto try_push_tx = [&](int raw_tx) {
            const int aligned = (raw_tx / align_q) * align_q;
            if (aligned < align_q * 2 || static_cast<int64_t>(aligned) * 2 > W) {
                return;
            }
            int snapped = aligned;
            for (int pref : {512, 256, 128, 64}) {
                if (pref <= aligned && pref >= align_q * 2 && (pref % align_q) == 0 &&
                    static_cast<int64_t>(pref) * 2 <= W) {
                    snapped = pref;
                    break;
                }
            }
            if (std::find(tx_cands.begin(), tx_cands.end(), snapped) == tx_cands.end() &&
                tx_cands.size() < 2) {
                tx_cands.push_back(snapped);
            }
        };
        try_push_tx(half_l1_tx);
        if (half_l1_tx >= 384) {
            try_push_tx(256);
        }
        try_push_tx(full_l1_tx);
        if (tx_cands.empty()) {
            return;
        }

        const ConeFastTileFit base_fit = evaluate_cone_fast_tile_fit(
            ctx, cursor, sg, sink_node, cut_mask, cursor.base, stack_budget, l1_budget);
        if (base_fit.internal_roots < 1) {
            return;
        }
        const int par_units = (std::max)(1, hierarchy.parallel_units);
        for (int cand_tx : tx_cands) {
            int chosen_ty = 0;
            for (int cand_ty : {16, 24, 8}) {
                if (static_cast<int64_t>(cand_ty) * 2 > H) {
                    continue;
                }
                const int64_t tiles_x = (W + cand_tx - 1) / cand_tx;
                const int64_t tiles_y = (H + cand_ty - 1) / cand_ty;
                if (tiles_x * tiles_y >= static_cast<int64_t>(2 * par_units)) {
                    chosen_ty = cand_ty;
                    break;
                }
            }
            if (chosen_ty <= 0) {
                continue;
            }
            ScopeTilePlan plan = ScopeTilePlan::for_hierarchy(hierarchy);
            plan.tile_x = cand_tx;
            plan.tile_y = chosen_ty;
            plan.fuse_outer_parallel = true;
            plan.lattice_level = FusionDepth::SlidingRing;

            ScheduleTree scratch = prepare_cone_scratch(plan);
            if (!sweep_subgraph_lattice(ctx, sg, FusionDepth::SlidingRing, /*allow_inline=*/true,
                                        scratch)) {
                continue;
            }
            const ConeFastTileFit scratch_fit = evaluate_cone_fast_tile_fit(
                ctx, cursor, sg, sink_node, cut_mask, scratch, stack_budget, l1_budget);
            if (scratch_fit.internal_roots != 0) {
                continue;
            }
            std::vector<EditOp> edits = diff_tree_to_edits(cursor.base, scratch);
            if (edits.empty()) {
                continue;
            }
            std::set<std::string> mutated;
            for (int fi : sg.func_indices) {
                if (fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size()) {
                    mutated.insert(ctx.dag.nodes[fi].name);
                }
            }
            double delta = subgraph_eliminated_root_delta_ns(ctx, cursor.base, scratch, sg);
            if (scratch_fit.all_fast_ring && scratch_fit.total_ring_bytes > 0) {
                delta += tier_staging_delta_ns(ctx, scratch_fit.total_ring_bytes, 2.5);
            }
            cursor.emit("FuseSubgraph:WholeConeFastTile", sink_node, sg.id, delta,
                        "co-tiled cone sink " + sink_node.name + " to " + std::to_string(cand_tx) +
                            "x" + std::to_string(chosen_ty) +
                            " so internal stencil stages fuse into L1/Stack sliding rings",
                        std::move(edits), /*clear_compute_with=*/false,
                        ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages |
                            ScheduleLock::SplitFactors,
                        std::move(mutated));
        }
        return;
    }

    if (hierarchy.has_shared_scratchpad()) {
        auto count_internal_pure_roots = [&](const ScheduleTree &tree) {
            int roots = 0;
            for (int fi : sg.func_indices) {
                if (fi == sink_node.topo_index || fi < 0 ||
                    static_cast<size_t>(fi) >= ctx.dag.nodes.size()) {
                    continue;
                }
                const FuncNode &fn = ctx.dag.nodes[fi];
                if (!fn.is_output && !is_extern_func(fn) &&
                    !(fn.is_wrapper && fn.producers.empty()) && !cut_mask.test(fi) &&
                    fn.stages.size() == 1 && fn.stages[0].is_pure &&
                    tree.funcs[fi].placement == PlacementKind::ComputeRoot) {
                    ++roots;
                }
            }
            return roots;
        };
        const int base_roots = count_internal_pure_roots(cursor.base);
        if (base_roots == 0) {
            return;
        }

        const int max_wg = (std::max)(32, hierarchy.max_workgroup_threads);
        const int max_rdim = (std::max)(1, ctx.tuning.grammar.max_register_tile_dim);
        const int reg_cap = max_live_ssa_unroll(
            sink_node, 0, ctx.hw_model, ctx.tuning.grammar.register_accum_utilization_cap);
        const int coarsen_y = (max_rdim >= 2 && reg_cap >= 2 &&
                               sink_node.root_bounds[1].extent_est >= 32) ?
                                  2 :
                                  1;

        for (const auto &[bx, by] : std::vector<std::pair<int, int>>{{32, 8}, {16, 8}}) {
            if (bx * by > max_wg || sink_node.root_bounds[0].extent_est < bx ||
                sink_node.root_bounds[1].extent_est < static_cast<int64_t>(by) * coarsen_y) {
                continue;
            }
            ScopeTilePlan plan = ScopeTilePlan::for_hierarchy(hierarchy);
            plan.lattice_level = FusionDepth::OuterTileComputeAt;
            plan.workgroup_x = bx;
            plan.workgroup_y = by;
            plan.micro_x = 1;
            plan.micro_y = coarsen_y;

            ScheduleTree scratch = prepare_cone_scratch(plan);
            if (!sweep_subgraph_lattice(ctx, sg, FusionDepth::OuterTileComputeAt,
                                        /*allow_inline=*/true, scratch,
                                        /*keep_high_fanout_root=*/false,
                                        /*preserve_gpu_hubs=*/true)) {
                continue;
            }
            if (count_internal_pure_roots(scratch) != 0) {
                continue;
            }
            std::vector<EditOp> edits = diff_tree_to_edits(cursor.base, scratch);
            if (edits.empty()) {
                continue;
            }
            std::set<std::string> mutated;
            for (int fi : sg.func_indices) {
                if (fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size()) {
                    mutated.insert(ctx.dag.nodes[fi].name);
                }
            }
            cursor.emit("FuseSubgraph:WholeConeFastTile", sink_node, sg.id,
                        subgraph_eliminated_root_delta_ns(ctx, cursor.base, scratch, sg),
                        "co-tiled GPU cone sink " + sink_node.name + " to " + std::to_string(bx) +
                            "x" + std::to_string(by) + " CTA (coarsen_y=" +
                            std::to_string(coarsen_y) +
                            ") so stencil hubs fuse into GPUShared within shared_budget",
                        std::move(edits), /*clear_compute_with=*/false,
                        ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages |
                            ScheduleLock::SplitFactors,
                        std::move(mutated));
        }
    }
}

void decide_subgraph_vertical_fusion(const DecisionCursor &cursor) {
    const TacticContext &ctx = cursor.ctx;
    const bool has_simt = ctx.hw_model.hierarchy.has_simt_workgroups();

    for (const Subgraph &sg : ctx.dag.subgraphs) {
        if ((ctx.target_subgraph_id >= 0 && sg.id != ctx.target_subgraph_id) ||
            sg.func_indices.size() < 2) {
            continue;
        }
        const FuncNode &sink_node = ctx.dag.nodes[sg.func_indices.back()];
        auto try_variant = [&](FusionDepth lvl, bool allow_inl, const std::string &desc,
                               bool keep_high_fanout = false, bool preserve_gpu_hubs = false) {
            ScheduleTree cand = cursor.base;
            if (!sweep_subgraph_lattice(ctx, sg, lvl, allow_inl, cand, keep_high_fanout,
                                        preserve_gpu_hubs)) {
                return;
            }
            std::vector<EditOp> edits = diff_tree_to_edits(cursor.base, cand);
            if (edits.empty()) {
                return;
            }
            std::set<std::string> mutated;
            for (int fi : sg.func_indices) {
                if (fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size()) {
                    mutated.insert(ctx.dag.nodes[fi].name);
                }
            }
            const std::string label = keep_high_fanout  ? "FuseSubgraph:SharedCut" :
                                      preserve_gpu_hubs ? "FuseSubgraph:SharedHubs" :
                                                          "FuseSubgraph";
            cursor.emit(label, sink_node, sg.id,
                        subgraph_eliminated_root_delta_ns(ctx, cursor.base, cand, sg), desc,
                        std::move(edits), /*clear_compute_with=*/false,
                        ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
                        std::move(mutated));
        };

        if (has_simt) {
            const bool has_gpu_hubs =
                std::any_of(sg.func_indices.begin(), sg.func_indices.end(), [&](int fi) {
                    return fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size() &&
                           ctx.dag.nodes[fi].consumers.size() >= 2;
                });
            if (!has_gpu_hubs || static_cast<int>(sg.func_indices.size()) <=
                                     ctx.tuning.tactics.non_inlined_lattice_max_nodes) {
                try_variant(
                    FusionDepth::OuterTileComputeAt, false,
                    "fused subgraph producers into liveness-packed GPUShared tiles without stencil inlining");
            }
            try_variant(
                FusionDepth::OuterTileComputeAt, true,
                "fused subgraph producers into liveness-packed GPUShared tiles and inlined pointwise helpers");
            if (has_gpu_hubs) {
                try_variant(
                    FusionDepth::OuterTileComputeAt, true,
                    "fused multi-consumer GPU stencil hubs into GPUShared/Register while inlining single-consumer helpers",
                    false, true);
            }
            decide_whole_cone_fast_tile_fusion(cursor, sg, sink_node);
            decide_khop_chain_horizon(cursor, sg, sink_node);
        } else {
            try_variant(
                FusionDepth::SlidingRing, true,
                "fused subgraph producers into L1/L2 sliding-window rings and inlined cheap helpers");
            try_variant(FusionDepth::OuterTileComputeAt, true,
                        "fused subgraph producers into per-tile L1/L2 buffers");
            decide_whole_cone_fast_tile_fusion(cursor, sg, sink_node);
            decide_chunked_stencil_chain(cursor, sg);
            const bool has_high_fanout =
                std::any_of(sg.func_indices.begin(), sg.func_indices.end(), [&](int fi) {
                    return fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size() &&
                           static_cast<int>(ctx.dag.nodes[fi].consumers.size()) >=
                               ctx.tuning.tactics.shared_hub_min_consumers;
                });
            const FuncScheduleSpec *sink_spec = cursor.spec_for(sink_node);
            int x_splits = 0;
            if (sink_spec && !sink_spec->stages.empty() && !sink_node.root_bounds.empty()) {
                for (const SplitDirective &sp : sink_spec->stages[0].splits) {
                    if (sp.old_var == sink_node.root_bounds[0].var ||
                        sp.old_var.find("pg_xtile") == 0) {
                        ++x_splits;
                    }
                }
            }
            if (has_high_fanout && x_splits < 2) {
                try_variant(
                    FusionDepth::OuterTileComputeAt, true,
                    "kept shared intermediates at root with sibling compute_with and fused tails",
                    true);
            }
            if (static_cast<int>(sg.func_indices.size()) <=
                ctx.tuning.tactics.non_inlined_lattice_max_nodes) {
                try_variant(
                    FusionDepth::SlidingRing, false,
                    "materialized stencil intermediates as folded sliding rings without inlining");
                try_variant(
                    FusionDepth::OuterTileComputeAt, false,
                    "staged boundary/stencil intermediates into per-tile L1/Stack buffers without inlining");
            }
            decide_cascaded_chain(cursor, sg, sink_node);
            decide_khop_chain_horizon(cursor, sg, sink_node);
        }
    }
}

// -----------------------------------------------------------------------------
// Branch 2: Multi-Octave Pyramid Topology (`SchedulePyramid`)
// -----------------------------------------------------------------------------

StageScheduleSpec build_zc_slice_stage(const FuncNode &n, const TacticContext &ctx,
                                       const std::string &pfx, bool add_zc_par) {
    StageScheduleSpec st;
    st.stage_index = 0;
    const int vec_mult = (std::max)(1, ctx.tuning.tactics.pyramid_hoist_vec_mult);
    const int unroll_y = (std::max)(1, ctx.tuning.tactics.pyramid_hoist_unroll_y);
    const int nat_v = natural_vector_lanes(n, ctx.hw_model.raw_profile);
    const int target_v =
        (n.root_bounds[0].extent_est >= static_cast<int64_t>(nat_v) * vec_mult * 2) ?
            (nat_v * vec_mult) :
            nat_v;
    const int vlanes = effective_vector_lanes(target_v, n.root_bounds[0].extent_est);
    const TailStrategy tail = n.round_up_safe ? TailStrategy::RoundUp : TailStrategy::GuardWithIf;
    const bool do_uy = (unroll_y >= 2 && n.root_bounds.size() >= 2 &&
                        n.root_bounds[1].extent_est >= static_cast<int64_t>(unroll_y) * 2);
    const std::string xo = pfx + "_xo";
    const std::string xi = pfx + "_xi";
    const std::string yo = pfx + "_yo";
    const std::string yi = pfx + "_yi";

    if (vlanes >= 2 && n.root_bounds[0].extent_est >= vlanes) {
        st.splits.push_back({n.root_bounds[0].var, xo, xi, vlanes, tail, false});
        st.bindings.push_back({xi, LoopAnnotation::Vectorize, false});
        st.reorder_vars.push_back(xi);
    } else {
        st.reorder_vars.push_back(n.root_bounds[0].var);
    }
    if (do_uy) {
        st.splits.push_back(
            {n.root_bounds[1].var, yo, yi, unroll_y, TailStrategy::GuardWithIf, false});
        st.bindings.push_back({yi, LoopAnnotation::Unroll, false});
        st.reorder_vars.push_back(yi);
    }
    if (vlanes >= 2 && n.root_bounds[0].extent_est >= vlanes) {
        st.reorder_vars.push_back(xo);
    }
    st.reorder_vars.push_back(do_uy ? yo : n.root_bounds[1].var);
    for (size_t d = 2; d < n.root_bounds.size(); ++d) {
        st.reorder_vars.push_back(n.root_bounds[d].var);
    }
    if (add_zc_par) {
        st.fuses.push_back({n.root_bounds[2].var, n.root_bounds[3].var, "pg_zc_par"});
        st.bindings.push_back({"pg_zc_par", LoopAnnotation::Parallel, false});
    }
    return st;
}

void emit_zc_hoist_for_host(const DecisionCursor &cursor, const FuncNode &host_node,
                            const std::vector<int> &members_to_consider,
                            const std::vector<int> &inline_above_host,
                            const std::string &variant_suffix) {
    const TacticContext &ctx = cursor.ctx;
    for (int inl_idx : inline_above_host) {
        const FuncNode &in_n = ctx.dag.nodes[inl_idx];
        const FuncScheduleSpec &ispec = cursor.base.funcs[inl_idx];
        if (!can_inline_func(in_n) || ispec.has_lock(ScheduleLock::Placement)) {
            return;
        }
    }

    std::vector<int> hoist_members;
    int64_t saved_bytes = 0;
    for (int u_idx : members_to_consider) {
        const FuncNode &un = ctx.dag.nodes[u_idx];
        const FuncScheduleSpec &us = cursor.base.funcs[u_idx];
        const bool materialize_inlined_octave =
            (us.placement == PlacementKind::ComputeInline && un.pyramid_octave >= 1 &&
             has_resample_or_stencil_out(ctx.dag, un));
        if (us.placement == PlacementKind::ComputeInline && !materialize_inlined_octave) {
            continue;
        }
        hoist_members.push_back(u_idx);
        saved_bytes += (std::max)(int64_t{64}, un.estimated_root_bytes);
    }
    if (hoist_members.empty()) {
        return;
    }

    std::vector<EditOp> edits;
    std::set<std::string> mutated{host_node.name};

    // Pass 1: detach all cone members from prior anchors so relocations succeed cleanly.
    for (int inl_idx : inline_above_host) {
        edits.push_back(PlaceRootOp{inl_idx, /*keep_loops=*/true});
        saved_bytes += (std::max)(int64_t{64}, ctx.dag.nodes[inl_idx].estimated_root_bytes);
    }
    edits.push_back(PlaceRootOp{host_node.topo_index, /*keep_loops=*/true});
    for (int u_idx : hoist_members) {
        edits.push_back(PlaceRootOp{u_idx, /*keep_loops=*/true});
    }

    // Pass 2: inline above-host nodes, set host `(z, c)` parallel stage, and attach hoisted cone.
    for (int inl_idx : inline_above_host) {
        edits.push_back(PlaceInlineOp{inl_idx});
        mutated.insert(ctx.dag.nodes[inl_idx].name);
    }
    edits.push_back(SetStagePlanOp{
        host_node.topo_index, build_zc_slice_stage(host_node, ctx, "pg_zc", /*add_zc_par=*/true)});

    for (int u_idx : hoist_members) {
        const FuncNode &un = ctx.dag.nodes[u_idx];
        const bool pure_2d_slice =
            (un.stages.size() == 1 && un.stages[0].is_pure && un.root_bounds.size() >= 2);
        edits.push_back(make_compute_at_op(u_idx, host_node.name, "pg_zc_par", MemoryType::Auto,
                                           /*hoist_storage=*/true,
                                           /*retile_after=*/!pure_2d_slice));
        if (pure_2d_slice) {
            edits.push_back(SetStagePlanOp{
                u_idx, build_zc_slice_stage(un, ctx, "pg_zcu", /*add_zc_par=*/false)});
        }
        mutated.insert(un.name);
    }

    cursor.emit(
        "SchedulePyramid:SliceHoist" + variant_suffix, host_node, host_node.subgraph_id,
        materialization_delta_ns(ctx, saved_bytes, 1.5) - static_cast<double>(hoist_members.size()),
        "hoisted multi-octave 4D pyramid inside fused parallel (" + host_node.root_bounds[2].var +
            ", " + host_node.root_bounds[3].var + ") slices of " + host_node.name +
            " so 2D octave slices stay cache-resident per thread",
        std::move(edits), /*clear_compute_with=*/false,
        ScheduleLock::Placement | ScheduleLock::Stages, std::move(mutated));
}

void decide_zc_pyramid_hoist(const DecisionCursor &cursor, const FuncNode &snode,
                             uint64_t llc_cap) {
    const TacticContext &ctx = cursor.ctx;
    const FuncScheduleSpec *ss = cursor.spec_for(snode);
    if (is_extern_func(snode) || snode.root_bounds.size() < 4 || snode.stages.size() != 1 ||
        !snode.stages[0].is_pure || !ss || ss->placement != PlacementKind::ComputeRoot ||
        ss->has_lock(ScheduleLock::Stages) ||
        snode.root_bounds[2].extent_est * snode.root_bounds[3].extent_est < 4) {
        return;
    }

    const int64_t z_ext = snode.root_bounds[2].extent_est;
    const int64_t c_ext = snode.root_bounds[3].extent_est;
    FuncBitSet cone(ctx.dag.nodes.size());
    cone.set(snode.topo_index);
    std::vector<int> cone_members;
    bool saw_pyramid_octave = (snode.pyramid_octave >= 1);

    for (int i = snode.topo_index - 1; i >= 0; --i) {
        const FuncNode &un = ctx.dag.nodes[i];
        const bool is_octave0_cut = (un.is_structural_cut && un.pyramid_octave == 0 &&
                                     un.cut_reason == CutReason::MultiscaleBoundary);
        if (un.is_output || is_extern_func(un) || is_octave0_cut ||
            un.root_bounds.size() != snode.root_bounds.size() ||
            un.root_bounds[2].extent_est != z_ext || un.root_bounds[3].extent_est != c_ext ||
            un.consumers.empty()) {
            continue;
        }
        bool all_in_cone = true;
        detail::for_each_direct_consumer_id(ctx.dag, un, [&](FuncId cid) {
            if (!cone.test(cid)) {
                all_in_cone = false;
            }
        });
        const uint64_t slice_2d_bytes =
            static_cast<uint64_t>((std::max<int64_t>)(1, un.estimated_root_bytes) /
                                  (std::max<int64_t>)(1, z_ext * c_ext));
        const FuncScheduleSpec *us = cursor.spec_for(un);
        if (!all_in_cone || slice_2d_bytes > llc_cap / 2 || !us ||
            us->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        cone.set(i);
        cone_members.push_back(i);
        saw_pyramid_octave |= (un.pyramid_octave >= 1);
    }
    if (cone_members.empty() || !saw_pyramid_octave) {
        return;
    }
    if ((cone & cursor.anchored_mask).any()) {
        for (size_t fi = 0; fi < cursor.base.funcs.size(); ++fi) {
            if (cone.test(static_cast<int>(fi)) ||
                cursor.base.funcs[fi].placement == PlacementKind::ComputeInline) {
                continue;
            }
            const FuncId ca = ctx.dag.find_node_index(cursor.base.funcs[fi].compute_at_func);
            const FuncId sa = ctx.dag.find_node_index(cursor.base.funcs[fi].store_at_func);
            if (cone.test(ca) || cone.test(sa)) {
                return;
            }
        }
    }

    if (snode.pyramid_octave == 0 && !snode.is_output && can_inline_func(snode) &&
        snode.consumers.size() == 1) {
        int oct1_host = -1;
        for (int u_idx : cone_members) {
            const FuncNode &un = ctx.dag.nodes[u_idx];
            if (un.pyramid_octave == 1 && un.stages.size() == 1 && un.stages[0].is_pure &&
                un.root_bounds.size() >= 4 && (oct1_host < 0 || u_idx > oct1_host)) {
                oct1_host = u_idx;
            }
        }
        if (oct1_host >= 0) {
            std::vector<int> above_oct1 = {snode.topo_index};
            std::vector<int> below_oct1;
            for (int u_idx : cone_members) {
                if (u_idx != oct1_host) {
                    (u_idx > oct1_host ? above_oct1 : below_oct1).push_back(u_idx);
                }
            }
            if (!below_oct1.empty()) {
                emit_zc_hoist_for_host(cursor, ctx.dag.nodes[oct1_host], below_oct1, above_oct1,
                                       "Octave1");
            }
        }
    }
    emit_zc_hoist_for_host(cursor, snode, cone_members, {}, "");
}

void decide_pyramid_octave_schedules(const DecisionCursor &cursor) {
    const TacticContext &ctx = cursor.ctx;
    if (ctx.dag.max_pyramid_depth < 2) {
        return;
    }
    const ExecutionHierarchy &hierarchy = ctx.hw_model.hierarchy;
    if (hierarchy.has_simt_workgroups()) {
        const int max_wg = (std::max)(32, hierarchy.max_workgroup_threads);
        std::vector<EditOp> edits;
        std::set<std::string> mutated;
        const FuncNode *first_node = nullptr;
        double delta = 0.0;

        for (const FuncNode &node : ctx.dag.nodes) {
            if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
                node.is_output || is_extern_func(node) || node.pyramid_octave < 1 ||
                node.stages.size() != 1 || !node.stages[0].is_pure || node.root_bounds.size() < 2) {
                continue;
            }
            const FuncScheduleSpec *orig = cursor.spec_for(node);
            if (!orig || orig->placement != PlacementKind::ComputeRoot ||
                orig->has_lock(ScheduleLock::Stages) ||
                orig->has_lock(ScheduleLock::SplitFactors) || cursor.has_attached_producers(node)) {
                continue;
            }
            const int64_t ext_x = node.root_bounds[0].extent_est;
            const int64_t ext_y = node.root_bounds[1].extent_est;
            ScopeTilePlan plan = ScopeTilePlan::for_hierarchy(hierarchy);
            plan.lattice_level = FusionDepth::AllRoot;
            if (ext_x <= 64 || ext_y <= 64) {
                plan.workgroup_x = 8;
                plan.workgroup_y = 8;
            } else if (ext_x <= 256 || ext_y <= 256) {
                plan.workgroup_x = 16;
                plan.workgroup_y = 8;
            } else {
                plan.workgroup_x = 16;
                plan.workgroup_y = 16;
                plan.micro_x = 2;
                plan.micro_y = 2;
            }
            if (plan.workgroup_x * plan.workgroup_y > max_wg) {
                plan.workgroup_y = (std::max)(1, max_wg / plan.workgroup_x);
            }
            FuncScheduleSpec scratch = *orig;
            apply_stage_schedules(scratch, node, ctx.trace, ctx.target, ctx.hw_model, plan,
                                  ctx.tuning.grammar);
            append_stage_plan_ops(node.topo_index, scratch, edits);
            edits.push_back(SetNeverPartitionOp{node.topo_index, true});
            if (first_node == nullptr) {
                first_node = &node;
            }
            mutated.insert(node.name);
            delta -= 0.15 * stage_est_ns(ctx, node);
        }
        if (first_node != nullptr && !edits.empty()) {
            cursor.emit(
                "SchedulePyramid:GpuOctaveSchedule", *first_node, first_node->subgraph_id, delta,
                "coordinated multi-octave GPU pyramid roots with resolution-adaptive blocks and never_partition_all",
                std::move(edits), /*clear_compute_with=*/false,
                ScheduleLock::Stages | ScheduleLock::SplitFactors, std::move(mutated));
        }
        return;
    }

    const uint64_t llc_cap = ctx.hw_model.memory.effective_budget(
        MemoryTierId::SLCOrLLC, ctx.hw_model.raw_profile.cache_hierarchy.l2_bytes_per_core * 2);
    for (int i = static_cast<int>(ctx.dag.nodes.size()) - 1; i >= 0; --i) {
        const FuncNode &snode = ctx.dag.nodes[i];
        if (ctx.target_subgraph_id < 0 || snode.subgraph_id == ctx.target_subgraph_id) {
            decide_zc_pyramid_hoist(cursor, snode, llc_cap);
        }
    }

    // Coordinated 3D CPU pyramid `(x, c, y)` storage layout + `never_partition_all`.
    ScheduleTree cand = cursor.base;
    std::set<std::string> mutated;
    const FuncNode *first_node = nullptr;
    double delta = 0.0;

    for (const FuncNode &node : ctx.dag.nodes) {
        if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
            node.is_output || is_extern_func(node) || node.pyramid_octave < 1) {
            continue;
        }
        const FuncScheduleSpec *orig = cursor.spec_for(node);
        if (!orig || orig->placement != PlacementKind::ComputeRoot ||
            orig->has_lock(ScheduleLock::Storage)) {
            continue;
        }
        bool touched =
            !orig->never_partition_all && set_never_partition(cand, node.topo_index, true);
        if (node.root_bounds.size() == 3 && orig->storage_order.empty()) {
            const int64_t ext_k = node.root_bounds[2].extent_est;
            const std::vector<std::string> pargs = get_pure_storage_args(node);
            if (ext_k >= 2 && ext_k <= ctx.tuning.grammar.small_rvar_unroll_product_cap &&
                pargs.size() == 3) {
                const std::vector<std::string> order = {pargs[0], pargs[2], pargs[1]};
                bool c_outer = false;
                if (!orig->stages.empty()) {
                    const StageScheduleSpec &st = orig->stages[0];
                    c_outer =
                        std::any_of(st.fuses.begin(), st.fuses.end(), [&](const FuseDirective &f) {
                            return f.var1 == pargs[2] || f.var2 == pargs[2];
                        });
                    if (!c_outer && std::none_of(st.splits.begin(), st.splits.end(),
                                                 [&](const SplitDirective &sp) {
                                                     return sp.old_var == pargs[2];
                                                 })) {
                        int c_pos = -1, y_pos = -1;
                        for (int k = 0; k < static_cast<int>(st.reorder_vars.size()); ++k) {
                            const std::string &v = st.reorder_vars[k];
                            if (v == pargs[2]) {
                                c_pos = k;
                            } else if (v == pargs[1] || v.rfind("pg_yo", 0) == 0) {
                                y_pos = k;
                            }
                        }
                        c_outer = c_pos >= 0 && (y_pos < 0 || c_pos > y_pos);
                    }
                }
                if (!c_outer) {
                    touched |= set_storage_layout(cand, node.topo_index, order, {}, 0);
                } else if (node.stages.size() == 1 && node.stages[0].is_pure &&
                           !orig->has_lock(ScheduleLock::Stages) &&
                           !orig->has_lock(ScheduleLock::SplitFactors)) {
                    std::string old_outer, old_inner;
                    find_root_host_anchors(node, ctx.trace, cursor.base, false, &old_outer,
                                           &old_inner);
                    FuncScheduleSpec scratch = *orig;
                    scratch.storage_order.clear();
                    ScopeTilePlan plan = ScopeTilePlan::for_hierarchy(hierarchy);
                    plan.lattice_level = FusionDepth::SlidingRing;
                    plan.inner_permute_non_stride1 = true;
                    apply_stage_schedules(scratch, node, ctx.trace, ctx.target, ctx.hw_model, plan,
                                          ctx.tuning.grammar);
                    ScheduleTree probe = cand;
                    if (!scratch.stages.empty() &&
                        set_stage_loops(probe, ctx.dag, node.topo_index, scratch.stages[0])) {
                        std::string new_outer, new_inner;
                        find_root_host_anchors(node, ctx.trace, probe, false, &new_outer,
                                               &new_inner);
                        if (!new_outer.empty() && (!cursor.has_attached_producers(node) ||
                                                   (!old_outer.empty() && !new_inner.empty()))) {
                            cand = std::move(probe);
                            set_storage_layout(cand, node.topo_index, order, {}, 0);
                            if (FuncScheduleSpec *fs = cand.spec_for(node)) {
                                fs->tile_x = scratch.tile_x;
                                fs->tile_y = scratch.tile_y;
                                fs->unroll_factor = scratch.unroll_factor;
                            }
                            auto remap_var = [](std::string &v, const std::string &from,
                                                const std::string &to) {
                                if (!from.empty() && !to.empty() && v == from) {
                                    v = to;
                                    return true;
                                }
                                return false;
                            };
                            for (size_t cfi = 0; cfi < cand.funcs.size(); ++cfi) {
                                FuncScheduleSpec &cfs = cand.funcs[cfi];
                                bool upd = false;
                                if (cfs.store_at_func == node.name) {
                                    upd |= remap_var(cfs.store_at_var, old_outer, new_outer);
                                }
                                if (cfs.compute_at_func == node.name) {
                                    upd |= remap_var(cfs.compute_at_var, old_outer, new_outer);
                                    upd |= remap_var(cfs.compute_at_var, old_inner, new_inner);
                                }
                                if (upd) {
                                    cfs.fold_storage.reset();
                                    if (cfs.placement == PlacementKind::StoreAtComputeAt &&
                                        (cfs.store_at_var.empty() || cfs.compute_at_var.empty() ||
                                         cfs.store_at_var == cfs.compute_at_var)) {
                                        cfs.placement = PlacementKind::ComputeAt;
                                        cfs.store_at_func.clear();
                                        cfs.store_at_var.clear();
                                    }
                                    if (const FuncNode *pn =
                                            ctx.dag.node_at(static_cast<FuncId>(cfi))) {
                                        apply_stage_schedules(cfs, *pn, ctx.trace, ctx.target,
                                                              ctx.hw_model, plan,
                                                              ctx.tuning.grammar);
                                    }
                                    mutated.insert(cfs.func_name);
                                }
                                for (StagingSpec &vn : cfs.stagings) {
                                    if (vn.effective_anchor_func() == node.name) {
                                        remap_var(vn.store_at_var, old_outer, new_outer);
                                        remap_var(vn.compute_at_var, old_outer, new_outer);
                                        remap_var(vn.compute_at_var, old_inner, new_inner);
                                    }
                                }
                            }
                            touched = true;
                        }
                    }
                }
            }
        }
        if (touched) {
            if (first_node == nullptr) {
                first_node = &node;
            }
            mutated.insert(node.name);
            delta -= 0.12 * stage_est_ns(ctx, node);
        }
    }
    if (first_node != nullptr) {
        std::vector<EditOp> edits = diff_tree_to_edits(cursor.base, cand);
        if (!edits.empty()) {
            cursor.emit(
                "SchedulePyramid:CpuOctaveLayout", *first_node, first_node->subgraph_id, delta,
                "aligned 3D CPU pyramid storage to (x, c, y) and set never_partition_all on pyramid octaves",
                std::move(edits), /*clear_compute_with=*/false,
                ScheduleLock::Storage | ScheduleLock::Stages, std::move(mutated));
        }
    }
}

// -----------------------------------------------------------------------------
// Branch 3: Consumer-Cone Splitting (`SplitConsumers`)
// -----------------------------------------------------------------------------

struct SplitConeCapacityTracker {
    const ExecutionHierarchy &hierarchy;
    uint64_t host_budget = 0;
    std::map<int, uint64_t> used_bytes;

    SplitConeCapacityTracker(const TacticContext &ctx, const ScheduleTree &tree)
        : hierarchy(ctx.hw_model.hierarchy),
          host_budget(tier_budget_bytes(ctx, hierarchy.shared_tile_tier)) {
        const bool shared_scratch = hierarchy.has_shared_scratchpad();
        for (size_t i = 0; i < tree.funcs.size() && i < ctx.dag.nodes.size(); ++i) {
            const FuncScheduleSpec &fs = tree.funcs[i];
            if ((fs.placement == PlacementKind::ComputeAt ||
                 fs.placement == PlacementKind::StoreAtComputeAt) &&
                !fs.compute_at_func.empty()) {
                const FuncId hid = ctx.dag.find_node_index(fs.compute_at_func);
                if (hid != kInvalidFuncId) {
                    const bool counts = shared_scratch ? (fs.memory_type == MemoryType::GPUShared) :
                                                         (fs.memory_type != MemoryType::Register);
                    if (counts) {
                        used_bytes[hid] += shared_scratch ? fs.est_l1_bytes : fs.est_l2_bytes;
                    }
                }
            }
            for (const StagingSpec &vn : fs.stagings) {
                if ((vn.kind != StagingKind::WrapEdge && vn.kind != StagingKind::SplitCone) ||
                    vn.est_bytes == 0) {
                    continue;
                }
                const bool counts = shared_scratch ?
                                        (vn.memory_type == MemoryType::GPUShared ||
                                         vn.memory_type == MemoryType::GPUSharedAsync) :
                                        (vn.memory_type != MemoryType::Register);
                if (counts) {
                    const FuncId aid = ctx.dag.find_node_index(vn.effective_anchor_func());
                    if (aid != kInvalidFuncId) {
                        used_bytes[aid] += vn.est_bytes;
                    }
                }
            }
        }
    }

    bool try_reserve(int host_idx, uint64_t add_bytes) {
        if (host_budget == 0 || add_bytes == 0) {
            return true;
        }
        uint64_t &cur = used_bytes[host_idx];
        if (cur + add_bytes > host_budget) {
            return false;
        }
        cur += add_bytes;
        return true;
    }
};

const FuncNode *resolve_sink_host_anchors(const DecisionCursor &cursor,
                                          const std::vector<int> &sink, int cons_idx, int prod_idx,
                                          bool has_simt, std::string &outer_var,
                                          std::string &inner_var) {
    const int h_idx =
        (cons_idx >= 0 && static_cast<size_t>(cons_idx) < sink.size()) ? sink[cons_idx] : -1;
    if (h_idx < 0 || h_idx == prod_idx) {
        return nullptr;
    }
    const FuncNode &hnode = cursor.ctx.dag.nodes[h_idx];
    return find_root_host_anchors(hnode, cursor.ctx.trace, cursor.base, has_simt, &outer_var,
                                  &inner_var) ?
               &hnode :
               nullptr;
}

void propose_inlined_stencil_clone(const DecisionCursor &cursor, const FuncNode &focus_node,
                                   const FuncNode &pnode, const std::vector<int> &sink) {
    const TacticContext &ctx = cursor.ctx;
    const FuncScheduleSpec *orig = cursor.spec_for(pnode);
    if (!orig ||
        (orig->placement != PlacementKind::ComputeInline &&
         orig->placement != PlacementKind::ComputeRoot) ||
        orig->has_lock(ScheduleLock::Placement) || has_staging(*orig, StagingKind::SplitCone) ||
        pnode.is_output || is_extern_func(pnode) || num_func_stages(pnode) != 1 ||
        pnode.consumers.size() < 2) {
        return;
    }
    const bool stencil_or_downsample_edge = std::any_of(
        focus_node.incoming_edges.begin(), focus_node.incoming_edges.end(),
        [&](const EdgeFootprint &ef) {
            if (ef.producer_name != pnode.name) {
                return false;
            }
            const int64_t sx = !ef.stencil_span_per_dim.empty() ? ef.stencil_span_per_dim[0] : 1;
            const int64_t sy = ef.stencil_span_per_dim.size() >= 2 ? ef.stencil_span_per_dim[1] : 1;
            return ef.is_downsample ||
                   sx * sy >= ctx.tuning.tactics.multi_consumer_stencil_min_area;
        });
    if (!stencil_or_downsample_edge) {
        return;
    }
    std::string outer_var, inner_var;
    const FuncNode *hnode = resolve_sink_host_anchors(
        cursor, sink, focus_node.topo_index, pnode.topo_index, false, outer_var, inner_var);
    if (!hnode) {
        return;
    }
    const int h_idx = hnode->topo_index;
    const std::string comp_v = !inner_var.empty() ? inner_var : outer_var;
    const std::string store_v = !inner_var.empty() ? outer_var : std::string{};
    const uint64_t clone_bytes = estimate_clone_footprint_bytes(
        ctx.dag, ctx.trace, pnode, *hnode, cursor.base.funcs[h_idx], store_v, comp_v);
    SplitConeCapacityTracker cap(ctx, cursor.base);
    if (!cap.try_reserve(h_idx, clone_bytes)) {
        return;
    }
    const int nat_v = natural_vector_lanes(pnode, ctx.hw_model.raw_profile);
    const int v_lanes = (std::min)(nat_v * ctx.tuning.grammar.max_vector_multiple, nat_v * 2);
    std::vector<EditOp> edits;
    if (orig->placement != PlacementKind::ComputeInline) {
        if (!can_inline_func(pnode) || !cursor.is_unanchored(pnode)) {
            return;
        }
        edits.push_back(PlaceInlineOp{pnode.topo_index});
    }
    edits.push_back(
        AddStagingOp{pnode.topo_index, make_split_cone_spec({focus_node.name}, hnode->name, comp_v,
                                                            store_v, MemoryType::Auto, v_lanes,
                                                            /*hoist_storage=*/true, clone_bytes)});
    cursor.emit("SplitConsumers:CloneInlinedStencil", pnode, hnode->subgraph_id,
                materialization_delta_ns(ctx, pnode.estimated_root_bytes, 0.75),
                "cloned multi-consumer producer into a local sliding window for stencil consumer " +
                    focus_node.name + " while keeping sparse consumers inlined",
                std::move(edits), /*clear_compute_with=*/false,
                ScheduleLock::Placement | ScheduleLock::Stages,
                {pnode.name, focus_node.name, hnode->name});
}

void decide_seed_split_consumers(
    const DecisionCursor &cursor, const std::vector<int> &sink,
    const std::set<std::pair<std::string, std::string>> &sparse_gather_edges) {
    const TacticContext &ctx = cursor.ctx;
    const ExecutionHierarchy &hierarchy = ctx.hw_model.hierarchy;
    const bool has_simt = hierarchy.has_simt_workgroups();
    const uint64_t slc_cap = tier_budget_bytes(ctx, MemoryTierId::SLCOrLLC);
    const uint64_t l2_cap = tier_budget_bytes(ctx, MemoryTierId::L2);
    const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);

    for (const FuncNode &pnode : ctx.dag.nodes) {
        if (pnode.is_output || is_extern_func(pnode) || num_func_stages(pnode) != 1) {
            continue;
        }
        const FuncScheduleSpec *orig_ps = cursor.spec_for(pnode);
        if (!orig_ps || orig_ps->has_lock(ScheduleLock::Placement) ||
            has_staging(*orig_ps, StagingKind::SplitCone)) {
            continue;
        }

        const std::vector<const FuncNode *> gather_direct_consumers =
            find_gather_consumers(ctx.dag, pnode, sparse_gather_edges);
        const bool spills_slc =
            (slc_cap > 0 &&
             static_cast<uint64_t>((std::max<int64_t>)(0, pnode.estimated_root_bytes)) > slc_cap);
        const bool inline_multi_hub =
            (orig_ps->placement == PlacementKind::ComputeInline && pnode.consumers.size() >= 2 &&
             (spills_slc || pnode.estimated_root_bytes > static_cast<int64_t>(l2_cap)));
        const bool root_gather_hub =
            (!gather_direct_consumers.empty() &&
             gather_direct_consumers.size() < pnode.consumers.size() && spills_slc);
        if (!has_simt && (inline_multi_hub || root_gather_hub)) {
            FuncBitSet gather_mask(ctx.dag.nodes.size());
            for (const FuncNode *gc : gather_direct_consumers) {
                gather_mask.set(gc->topo_index);
            }
            detail::for_each_direct_consumer_id(ctx.dag, pnode, [&](FuncId cid) {
                if (gather_mask.test(cid)) {
                    return;
                }
                const FuncNode *cn = ctx.dag.node_at(cid);
                if (cn &&
                    (ctx.target_subgraph_id < 0 || cn->subgraph_id == ctx.target_subgraph_id)) {
                    propose_inlined_stencil_clone(cursor, *cn, pnode, sink);
                }
            });
        }
        if (orig_ps->placement != PlacementKind::ComputeRoot) {
            continue;
        }

        const double gather_delta = materialization_delta_ns(ctx, pnode.estimated_root_bytes, 1.0);
        if (!gather_direct_consumers.empty()) {
            if (gather_direct_consumers.size() == pnode.consumers.size()) {
                propose_inline_func(
                    cursor.out, "SplitConsumers:GatherSplitCone", pnode, gather_delta * 0.85,
                    "inlined sparsely gathered producer so only indexed points are evaluated");
                continue;
            }
            if (pnode.consumers.size() >= 2) {
                SplitConeCapacityTracker cap(ctx, cursor.base);
                std::vector<EditOp> edits;
                std::vector<std::string> cloned_for;
                const int vlanes =
                    has_simt ? 1 : natural_vector_lanes(pnode, ctx.hw_model.raw_profile);
                for (const FuncNode *gcons : gather_direct_consumers) {
                    std::string outer_var, inner_var;
                    const FuncNode *hnode = resolve_sink_host_anchors(
                        cursor, sink, gcons->topo_index, pnode.topo_index, has_simt, outer_var,
                        inner_var);
                    if (!hnode) {
                        continue;
                    }
                    const int h_idx = hnode->topo_index;
                    const std::string comp_v =
                        (!has_simt && !inner_var.empty()) ? inner_var : outer_var;
                    const std::string store_v =
                        (!has_simt && !inner_var.empty()) ? outer_var : std::string{};
                    const MemoryType mem =
                        hierarchy.has_shared_scratchpad() ? MemoryType::GPUShared : MemoryType::Auto;
                    const uint64_t clone_bytes =
                        estimate_clone_footprint_bytes(ctx.dag, ctx.trace, pnode, *hnode,
                                                       cursor.base.funcs[h_idx], store_v, comp_v);
                    if (!cap.try_reserve(h_idx, clone_bytes)) {
                        continue;
                    }
                    edits.push_back(AddStagingOp{
                        pnode.topo_index,
                        make_split_cone_spec({gcons->name}, hnode->name, comp_v, store_v, mem,
                                             vlanes, /*hoist_storage=*/!has_simt, clone_bytes)});
                    cloned_for.push_back(gcons->name);
                }
                if (!edits.empty()) {
                    cursor.emit(
                        "SplitConsumers:GatherSplitCone", pnode, pnode.subgraph_id, gather_delta,
                        "cloned sparse-gather consumer path (" + join_strings(cloned_for, ", ") +
                            ") via clone_in to avoid evaluating unused producer points",
                        std::move(edits), /*clear_compute_with=*/false, ScheduleLock::Placement,
                        {pnode.name});
                }
                if (has_simt && can_inline_func(pnode) && spills_slc) {
                    propose_inline_func(
                        cursor.out, "SplitConsumers:GatherInlineLargeHub", pnode,
                        gather_delta - 1.0,
                        "inlined DRAM-spilling sparse-gather hub to eliminate full-volume root traffic");
                }
            }
            continue;
        }

        // Disjoint scatter/reduction multi-subgraph cone split on CPU.
        if (has_simt || pnode.consumers.size() < 2 ||
            total_node_alu_ops(pnode) > ctx.tuning.grammar.max_inlined_ast_ops) {
            continue;
        }
        std::vector<const FuncNode *> scatter_or_red;
        std::set<int> consumer_sgs;
        detail::for_each_direct_consumer_id(ctx.dag, pnode, [&](FuncId cid) {
            if (const FuncNode *cn = ctx.dag.node_at(cid)) {
                consumer_sgs.insert(cn->subgraph_id);
                if (any_stage(*cn, [](const StageAnalysis &sa) {
                        return sa.has_scatter_store || !sa.rvars.empty();
                    })) {
                    scatter_or_red.push_back(cn);
                }
            }
        });
        if (consumer_sgs.size() < 2 || scatter_or_red.empty() || !can_inline_func(pnode) ||
            !cursor.is_unanchored(pnode)) {
            continue;
        }
        const int vlanes = (std::max)(8, natural_vector_lanes(pnode, ctx.hw_model.raw_profile));
        std::vector<EditOp> edits;
        std::set<std::string> mutated{pnode.name};
        for (const FuncNode *sc : scatter_or_red) {
            std::string outer_var, inner_var;
            const FuncNode *hnode = resolve_sink_host_anchors(
                cursor, sink, sc->topo_index, pnode.topo_index, false, outer_var, inner_var);
            if (!hnode) {
                continue;
            }
            std::string comp_v = !inner_var.empty() ? inner_var : outer_var;
            const FuncScheduleSpec &hspec = cursor.base.funcs[hnode->topo_index];
            const StageScheduleSpec *st1 =
                any_stage(*hnode, [](const StageAnalysis &sa) { return sa.has_scatter_store; }) ?
                    find_stage_spec(hspec, 1) :
                    nullptr;
            if (st1 != nullptr && hnode->root_bounds.size() >= 2) {
                const SimulatedStage usim = simulate_stage_loops(*hnode, ctx.trace, *st1);
                for (int k = static_cast<int>(usim.inner_to_outer.size()) - 1; usim.valid && k >= 0;
                     --k) {
                    if (!usim.inner_to_outer[k].is_rvar) {
                        comp_v = usim.inner_to_outer[k].var;
                        break;
                    }
                }
            }
            const StageScheduleSpec *anchor_stage =
                st1 != nullptr ? st1 : find_stage_spec(hspec, 0);
            std::vector<int64_t> pbox;
            uint64_t b = 0;
            if (!anchor_stage ||
                !compute_producer_box_at_loop(ctx, pnode, *hnode, *anchor_stage, comp_v, pbox, b)) {
                continue;
            }
            const MemoryType mem =
                (b > 0 && b <= stack_budget) ? MemoryType::Stack : MemoryType::Auto;
            edits.push_back(
                AddStagingOp{pnode.topo_index,
                             make_split_cone_spec({sc->name}, hnode->name, comp_v, {}, mem, vlanes,
                                                  /*hoist_storage=*/mem != MemoryType::Stack, b)});
            mutated.insert(hnode->name);
        }
        if (!edits.empty()) {
            edits.push_back(PlaceInlineOp{pnode.topo_index});
            cursor.emit(
                "SplitConsumers:GatherSplitCone", pnode, pnode.subgraph_id, gather_delta,
                "split disjoint consumer cones via clone_in into local Stack buffers and inlined base producer",
                std::move(edits), /*clear_compute_with=*/false,
                ScheduleLock::Placement | ScheduleLock::Storage, std::move(mutated));
        }
    }
}

struct BranchTarget {
    std::string direct_caller;
    int host_idx = -1;
    std::string outer_var;
    std::string inner_var;
};

bool resolve_branch_targets(const ScheduleTree &base_tree, const FuncGraphInfo &dag,
                            const FuncNode &pnode, const std::vector<int> &sink,
                            const ExecutionHierarchy &hierarchy,
                            std::vector<BranchTarget> &branches) {
    const bool has_simt = hierarchy.has_simt_workgroups();
    FuncBitSet distinct_hosts(dag.nodes.size());
    for (const std::string &dc_name : pnode.consumers) {
        const FuncNode *dc_node = dag.find_node(dc_name);
        if (!dc_node || is_extern_func(*dc_node)) {
            return false;
        }
        const int dc_idx = dc_node->topo_index;
        int h_idx = -1;
        if (base_tree.funcs[dc_idx].placement == PlacementKind::ComputeInline) {
            const auto sites = collect_effective_read_sites(dag, base_tree, dc_idx);
            h_idx = sites.empty() ? -1 : single_root_host_for_sites(sites, sink);
        } else if (dc_idx >= 0 && static_cast<size_t>(dc_idx) < sink.size()) {
            h_idx = sink[dc_idx];
        }
        if (h_idx < 0) {
            return false;
        }
        const FuncScheduleSpec &h_spec = base_tree.funcs[h_idx];
        if (is_extern_func(dag.nodes[h_idx]) || h_spec.stages.empty() ||
            h_spec.placement != PlacementKind::ComputeRoot) {
            return false;
        }
        int host_stage_idx = 0;
        if (dc_name == dag.nodes[h_idx].name) {
            for (const EdgeFootprint &ef : dag.nodes[h_idx].incoming_edges) {
                if (ef.producer_name == pnode.name && ef.consumer_stage >= 0 &&
                    find_stage_spec(h_spec, ef.consumer_stage) != nullptr) {
                    host_stage_idx = ef.consumer_stage;
                    break;
                }
            }
        }
        const StageScheduleSpec *hst0 = find_stage_spec(h_spec, host_stage_idx);
        if (hst0 == nullptr) {
            return false;
        }
        std::string outer_v, inner_v;
        const LoopAnnotation target_ann = hierarchy.grid_annotation;
        for (int k = static_cast<int>(hst0->reorder_vars.size()) - 1; k >= 0; --k) {
            const std::string &vn = hst0->reorder_vars[k];
            if (get_loop_annotation(*hst0, vn) == target_ann) {
                outer_v = vn;
                if (!has_simt && k >= 1 &&
                    get_loop_annotation(*hst0, hst0->reorder_vars[k - 1]) ==
                        LoopAnnotation::Serial) {
                    inner_v = hst0->reorder_vars[k - 1];
                }
                break;
            }
        }
        if (outer_v.empty()) {
            return false;
        }
        distinct_hosts.set(h_idx);
        branches.push_back(BranchTarget{dc_name, h_idx, outer_v, inner_v});
    }
    if (distinct_hosts.count() < 2) {
        return false;
    }
    std::stable_sort(
        branches.begin(), branches.end(),
        [](const BranchTarget &a, const BranchTarget &b) { return a.host_idx > b.host_idx; });
    return true;
}

void decide_cegar_soft_cut_clones(const DecisionCursor &cursor, const FuncNode &focus_node,
                                  const std::vector<int> &sink) {
    const TacticContext &ctx = cursor.ctx;
    const GrammarConfig &gtune = ctx.tuning.grammar;
    const TacticsConfig &ttune = ctx.tuning.tactics;
    if (gtune.clone_in_max_consumers < 2) {
        return;
    }
    const FuncScheduleSpec *cur_spec = cursor.spec_for(focus_node);
    if (cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::Placement)) {
        return;
    }
    const ExecutionHierarchy &hierarchy = ctx.hw_model.hierarchy;
    const bool has_simt = hierarchy.has_simt_workgroups();
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const double ridge = (std::max)(1.0, hw.memory_system.ridge_point_flops_per_byte);

    for (int p_idx : collect_clone_candidates(ctx.dag, focus_node)) {
        if (p_idx < 0 || p_idx >= static_cast<int>(ctx.dag.nodes.size())) {
            continue;
        }
        const FuncNode &pnode = ctx.dag.nodes[p_idx];
        if (!has_simt && p_idx != focus_node.topo_index) {
            propose_inlined_stencil_clone(cursor, focus_node, pnode, sink);
        }
        const FuncScheduleSpec *orig = cursor.spec_for(pnode);
        if (!orig || orig->placement != PlacementKind::ComputeRoot ||
            orig->has_lock(ScheduleLock::Placement) || has_staging(*orig, StagingKind::SplitCone) ||
            is_hard_semantic_cut_node(pnode) || num_func_stages(pnode) != 1 ||
            any_outgoing_edge_has_gather(ctx.dag, pnode)) {
            continue;
        }
        bool upstream_locked = false;
        std::vector<int> attached_upstream;
        for (size_t ui = 0; ui < cursor.base.funcs.size(); ++ui) {
            const FuncScheduleSpec &ufs = cursor.base.funcs[ui];
            if (is_nested_placement(ufs.placement) &&
                (ufs.compute_at_func == pnode.name || ufs.store_at_func == pnode.name)) {
                if (!can_inline_func(ctx.dag.nodes[ui]) || ufs.has_lock(ScheduleLock::Placement)) {
                    upstream_locked = true;
                    break;
                }
                attached_upstream.push_back(static_cast<int>(ui));
            }
        }
        const size_t m = pnode.consumers.size();
        if (upstream_locked || m < 2 || static_cast<int>(m) > gtune.clone_in_max_consumers) {
            continue;
        }
        const int64_t alu_ops = total_node_alu_ops(pnode);
        const double lhs_flops =
            static_cast<double>(m - 1) * static_cast<double>((std::max)(int64_t{1}, alu_ops));
        const double rhs_dram = ridge * static_cast<double>(m + 1) *
                                static_cast<double>((std::max)(1, pnode.bytes_per_point));
        std::vector<BranchTarget> branches;
        if (lhs_flops >= rhs_dram ||
            !resolve_branch_targets(cursor.base, ctx.dag, pnode, sink, hierarchy, branches)) {
            continue;
        }

        const int v_lanes = has_simt ? 1 : natural_vector_lanes(pnode, hw);
        SplitConeCapacityTracker cap(ctx, cursor.base);
        std::vector<EditOp> base_edits;
        std::set<std::string> mutated = {pnode.name};

        for (int ui : attached_upstream) {
            base_edits.push_back(PlaceInlineOp{ui});
        }
        for (size_t bi = 1; bi < branches.size(); ++bi) {
            const BranchTarget &br = branches[bi];
            const std::string comp_v =
                (!has_simt && !br.inner_var.empty()) ? br.inner_var : br.outer_var;
            const std::string store_v =
                (!has_simt && !br.inner_var.empty()) ? br.outer_var : std::string{};
            const MemoryType mem =
                hierarchy.has_shared_scratchpad() ? MemoryType::GPUShared : MemoryType::Auto;
            const uint64_t clone_bytes = estimate_clone_footprint_bytes(
                ctx.dag, ctx.trace, pnode, ctx.dag.nodes[br.host_idx],
                cursor.base.funcs[br.host_idx], store_v, comp_v);
            if (!cap.try_reserve(br.host_idx, clone_bytes)) {
                continue;
            }
            base_edits.push_back(AddStagingOp{
                pnode.topo_index,
                make_split_cone_spec({br.direct_caller}, ctx.dag.nodes[br.host_idx].name, comp_v,
                                     store_v, mem, v_lanes,
                                     /*hoist_storage=*/!has_simt || !br.inner_var.empty(),
                                     clone_bytes, ttune.clone_block_x, ttune.clone_block_y)});
            mutated.insert(ctx.dag.nodes[br.host_idx].name);
        }

        const BranchTarget &prim = branches[0];
        const FuncNode &prim_host = ctx.dag.nodes[prim.host_idx];
        const double delta = materialization_delta_ns(ctx, pnode.estimated_root_bytes, 1.0);

        const FuncNode *prim_dc_ptr = cursor.node_by_name(prim.direct_caller);
        if (!prim_dc_ptr) {
            continue;
        }
        if (can_inline_func(pnode) && alu_ops <= gtune.max_inlined_ast_ops / 2) {
            const FuncNode &prim_dc = *prim_dc_ptr;
            int sites_in_dc = 0;
            for (const EdgeFootprint &ef : prim_dc.incoming_edges) {
                if (ef.producer_name == pnode.name) {
                    sites_in_dc += (std::max)(1, ef.call_site_count);
                }
            }
            const double inline_extra_flops =
                static_cast<double>((std::max)(0, sites_in_dc + static_cast<int>(m) - 2)) *
                static_cast<double>((std::max)(int64_t{1}, alu_ops));
            if (inline_extra_flops < rhs_dram) {
                std::vector<EditOp> inl_edits = base_edits;
                inl_edits.push_back(
                    PlaceInlineOp{pnode.topo_index, ttune.soft_cut_inline_roofline_scale});
                cursor.emit(
                    "SplitConsumers:CloneSoftCutInline", pnode, prim_host.subgraph_id, delta * 1.15,
                    "cloned secondary consumer branches and inlined primary branch to eliminate root buffer",
                    std::move(inl_edits), /*clear_compute_with=*/true,
                    ScheduleLock::Placement | ScheduleLock::Stages, mutated);
            }
        }

        const FuncScheduleSpec &prim_dc_spec = cursor.base.funcs[prim_dc_ptr->topo_index];
        const bool prim_dc_fused = is_nested_placement(prim_dc_spec.placement) &&
                                   prim_dc_spec.compute_at_func == prim_host.name &&
                                   !prim_dc_spec.compute_at_var.empty();
        PlaceComputeAtOp prim_place =
            (!prim_dc_fused && !has_simt && !prim.inner_var.empty()) ?
                make_sliding_op(pnode.topo_index, prim_host.name, prim.outer_var, prim.inner_var) :
                make_compute_at_op(pnode.topo_index, prim_host.name,
                                   prim_dc_fused ? prim_dc_spec.compute_at_var : prim.outer_var,
                                   hierarchy.has_shared_scratchpad() ? MemoryType::GPUShared :
                                                                       MemoryType::Auto,
                                   !has_simt);
        prim_place.scale_roofline = ttune.soft_cut_clone_roofline_scale;
        base_edits.push_back(std::move(prim_place));

        const std::vector<std::string> p_vars = get_pure_storage_args(pnode);
        if (!p_vars.empty()) {
            StageScheduleSpec clean_st;
            clean_st.stage_index = 0;
            clean_st.reorder_vars = p_vars;
            if (!has_simt && v_lanes > 1) {
                split_loop_in_place(clean_st, p_vars[0], "pg_vxo", "pg_vxi", v_lanes,
                                    TailStrategy::GuardWithIf, false);
                set_loop_annotation(clean_st, "pg_vxi", LoopAnnotation::Vectorize);
            } else if (has_simt) {
                for (size_t d = 0; d < (std::min)(size_t{2}, p_vars.size()); ++d) {
                    set_loop_annotation(clean_st, p_vars[d], LoopAnnotation::GPUThread);
                }
            }
            base_edits.push_back(
                SetStagePlanOp{pnode.topo_index, std::move(clean_st), v_lanes, 1, 1});
        }
        mutated.insert(prim_host.name);
        cursor.emit(
            "SplitConsumers:CloneSoftCut", pnode, prim_host.subgraph_id, delta,
            "dissolved multi-consumer soft cut via clone_in so each branch computes locally",
            std::move(base_edits), /*clear_compute_with=*/true,
            ScheduleLock::Placement | ScheduleLock::Stages, std::move(mutated));
    }
}

// -----------------------------------------------------------------------------
// Branch 4: LCA Placement Lattice (`PlaceFunc`)
// -----------------------------------------------------------------------------

void decide_seed_group_merge(const DecisionCursor &cursor, const std::vector<int> &sink) {
    const TacticContext &ctx = cursor.ctx;
    const ExecutionHierarchy &hierarchy = ctx.hw_model.hierarchy;
    const bool has_simt = hierarchy.has_simt_workgroups();
    const uint64_t sh_cap = shared_merge_budget(tier_budget_bytes(ctx, MemoryTierId::GPUShared));

    std::vector<std::pair<int, int64_t>> root_prods;
    for (const FuncNode &node : ctx.dag.nodes) {
        if (node.is_output || is_extern_func(node)) {
            continue;
        }
        const FuncScheduleSpec *ps = cursor.spec_for(node);
        if (!ps || ps->placement != PlacementKind::ComputeRoot ||
            ps->has_lock(ScheduleLock::Placement) || any_stage(node, [](const StageAnalysis &sa) {
                return sa.algebra.scan.has_value() && sa.pure_dims.empty();
            })) {
            continue;
        }
        root_prods.emplace_back(node.topo_index, (std::max)(int64_t{1}, node.estimated_root_bytes));
    }
    std::stable_sort(root_prods.begin(), root_prods.end(),
                     [](const auto &a, const auto &b) { return a.second > b.second; });

    int merge_prods_tried = 0;
    for (const auto &[p_idx, sink_bytes] : root_prods) {
        if (merge_prods_tried >= ctx.tuning.tactics.max_merge_producers) {
            break;
        }
        const FuncNode &pnode = ctx.dag.nodes[p_idx];
        const double saved_ns = root_materialization_ns(ctx.hw_model, sink_bytes);

        if (total_node_alu_ops(pnode) <= ctx.tuning.grammar.max_inlined_ast_ops * 2) {
            propose_inline_func(cursor.out, "PlaceFunc:GroupMerge", pnode,
                                -ctx.tuning.tactics.inline_savings_share * saved_ns,
                                "inlined cheap producer into consumers to avoid " +
                                    format_bytes(static_cast<double>(sink_bytes)) + " root buffer");
        }

        const auto sites = collect_effective_read_sites(ctx.dag, cursor.base, p_idx);
        const int single_host = single_root_host_for_sites(sites, sink);
        if (single_host < 0 || single_host == p_idx || !cursor.is_unanchored(pnode) ||
            any_stage(
                pnode, [](const StageAnalysis &sa) { return sa.algebra.scatter.has_value(); })) {
            continue;
        }

        const FuncNode &hnode = ctx.dag.nodes[single_host];
        std::string outer_var, inner_var;
        if (!find_root_host_anchors(hnode, ctx.trace, cursor.base, has_simt, &outer_var,
                                    &inner_var)) {
            continue;
        }
        ++merge_prods_tried;

        if (hierarchy.has_shared_scratchpad()) {
            std::vector<int64_t> cbox(hnode.root_bounds.size(), 1);
            if (!cbox.empty()) {
                cbox[0] = (std::min<int64_t>)(ctx.tuning.tactics.shared_merge_block_x,
                                              hnode.root_bounds[0].extent_est);
            }
            if (cbox.size() >= 2) {
                cbox[1] = (std::min<int64_t>)(ctx.tuning.tactics.shared_merge_block_y,
                                              hnode.root_bounds[1].extent_est);
            }
            const std::vector<int64_t> pbox =
                compute_exact_producer_box_extents(ctx.dag, pnode, hnode, cbox);
            const uint64_t sh_bytes = compute_box_bytes(pnode, pbox);
            if (sh_bytes == 0 || sh_bytes > sh_cap) {
                continue;
            }
            cursor.emit(
                "PlaceFunc:GroupMerge", pnode, hnode.subgraph_id, -saved_ns,
                "staged " + format_bytes(static_cast<double>(sh_bytes)) +
                    " block tile in GPUShared at " + hnode.name + "." + outer_var +
                    " to fuse into consumer kernel",
                {make_compute_at_op(pnode.topo_index, hnode.name, outer_var, MemoryType::GPUShared,
                                    false, false, true, FusionDepth::OuterTileComputeAt, pbox)},
                /*clear_compute_with=*/false,
                ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
                {pnode.name});
            continue;
        }

        const std::string at_v = !inner_var.empty() ? inner_var : outer_var;
        cursor.emit("PlaceFunc:GroupMerge", pnode, hnode.subgraph_id,
                    -ctx.tuning.tactics.tile_savings_share * saved_ns,
                    "fused per-tile into " + hnode.name + "." + at_v +
                        " to eliminate root round-trip",
                    {make_compute_at_op(pnode.topo_index, hnode.name, at_v, MemoryType::Auto,
                                        !inner_var.empty(), /*retile_after=*/true)},
                    /*clear_compute_with=*/false, ScheduleLock::Placement | ScheduleLock::Stages,
                    {pnode.name});

        const int64_t span_y = max_outgoing_stencil_span(ctx.dag, pnode, 1);
        const FuncScheduleSpec *hs = cursor.spec_for(hnode);
        if (inner_var.empty() || pnode.root_bounds.size() < 2 || hnode.root_bounds.size() < 2 ||
            hs == nullptr || hs->stages.empty() || span_y < ctx.tuning.tactics.min_sliding_span_y ||
            span_y > ctx.tuning.tactics.max_sliding_span_y) {
            continue;
        }
        const StageLoopMetadata hmd = compute_stage_loop_metadata(hnode, *hs, 0);
        auto root_it = hmd.origin_dim.find(inner_var);
        const auto inner_fp = compute_loop_footprint(hnode, ctx.trace, hs->stages[0], inner_var);
        bool can_slide_y = !hnode.has_boundary_clamp_select && inner_fp.has_value() &&
                           root_it != hmd.origin_dim.end() &&
                           root_it->second == hnode.root_bounds[1].var;
        for (const EdgeFootprint &ef : hnode.incoming_edges) {
            if (ef.producer_name == pnode.name &&
                (ef.is_downsample || !ef.relation.supports_sliding_along(1))) {
                can_slide_y = false;
                break;
            }
        }
        if (!can_slide_y) {
            continue;
        }
        const std::vector<int64_t> req_pbox =
            compute_exact_producer_box_extents(ctx.dag, pnode, hnode, inner_fp->pure_box);
        const int fold_f = compute_sliding_fold_factor(
            (std::max<int64_t>)(span_y, req_pbox.size() >= 2 ? req_pbox[1] : span_y) + 1,
            pnode.root_bounds[1].extent_est, ctx.tuning.tactics.max_sliding_fold);
        if (fold_f == 0) {
            continue;
        }
        PlaceComputeAtOp slide_op = make_sliding_op(pnode.topo_index, hnode.name, outer_var,
                                                    inner_var, pnode.root_bounds[1].var, fold_f);
        slide_op.retile_after = true;
        slide_op.retile_depth = FusionDepth::SlidingRing;
        cursor.emit("PlaceFunc:GroupMerge", pnode, hnode.subgraph_id, -saved_ns,
                    "fused as " + std::to_string(fold_f) + "-row sliding window inside " +
                        hnode.name + "." + inner_var + " to reuse stencil rows in cache",
                    {std::move(slide_op)}, /*clear_compute_with=*/false,
                    ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
                    {pnode.name});
    }
}

// Single-bottleneck CEGAR placement dispatcher (`BottleneckInline`, `OutwardHoist`,
// `InwardFusion`, `LcaLadderStep`, `RootParallelFuse`).
void decide_cegar_placement(const DecisionCursor &cursor, const FuncNode &node,
                            const FuncScheduleSpec &orig) {
    const TacticContext &ctx = cursor.ctx;
    if (orig.has_lock(ScheduleLock::Placement)) {
        return;
    }
    const ExecutionHierarchy &hierarchy = ctx.hw_model.hierarchy;
    const bool has_simt = hierarchy.has_simt_workgroups();
    const bool shared_scratch = hierarchy.has_shared_scratchpad();
    const GrammarConfig &gtune = ctx.tuning.grammar;
    const SearchConfig &stune = ctx.tuning.search;
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const FuncProfileMetrics metrics = lookup_func_metrics(ctx, node.name);
    const double base_delta = -0.15 * stage_est_ns(ctx, node);

    // 1. BottleneckInline.
    if (orig.placement != PlacementKind::ComputeInline && can_inline_func(node) &&
        cursor.is_unanchored(node)) {
        const int64_t alu = total_node_alu_ops(node);
        const int64_t stencil_area =
            (std::max<int64_t>)(1, max_outgoing_stencil_span(ctx.dag, node, 0) *
                                       max_outgoing_stencil_span(ctx.dag, node, 1));
        if (static_cast<int>(node.consumers.size()) <= gtune.inline_max_fanout &&
            alu <= gtune.max_inlined_ast_ops &&
            alu * stencil_area <= gtune.max_inlined_ast_ops * 2) {
            propose_inline_func(
                cursor.out, "PlaceFunc:BottleneckInline", node, base_delta,
                "inlined profiled bottleneck producer into consumer(s) to eliminate buffer traffic",
                /*clear_compute_with=*/true);
        }
    }

    // 2. OutwardHoist (over-recomputed attached producer).
    if (!node.is_output && !node.is_extern && metrics.points_required_at_root > 0 &&
        static_cast<double>(metrics.points_computed) >
            stune.cegar_recompute_ratio * static_cast<double>(metrics.points_required_at_root)) {
        if (orig.placement == PlacementKind::ComputeAt && !orig.compute_at_func.empty() &&
            !orig.compute_at_var.empty() && !has_simt) {
            const FuncNode *cons_node = cursor.node_by_name(orig.compute_at_func);
            const FuncScheduleSpec *cons = cons_node ? cursor.spec_for(*cons_node) : nullptr;
            if (cons && !cons->stages.empty()) {
                const auto &rvars = cons->stages[0].reorder_vars;
                auto it = std::find(rvars.begin(), rvars.end(), orig.compute_at_var);
                if (it != rvars.end() && (it + 1) != rvars.end()) {
                    const std::string outer_store_var = *(it + 1);
                    if (!is_fused_source_var(cons->stages[0], outer_store_var) &&
                        outer_store_var != orig.compute_at_var) {
                        propose_sliding_window_func(
                            cursor.out, "PlaceFunc:OutwardHoist", node, node.subgraph_id,
                            orig.compute_at_func, outer_store_var, orig.compute_at_var, "", 0,
                            base_delta,
                            "hoisted storage to " + orig.compute_at_func + "." + outer_store_var +
                                " (StoreAtComputeAt) to cut redundant recomputation",
                            ScheduleLock::Placement | ScheduleLock::Storage, true);
                    }
                }
            }
        }
        if (orig.placement != PlacementKind::ComputeRoot && ctx.baseline_tree != nullptr) {
            if (const FuncScheduleSpec *root_tmpl = ctx.baseline_tree->spec_for(node)) {
                std::set<std::string> mutated = {node.name};
                if (!orig.compute_at_func.empty()) {
                    mutated.insert(orig.compute_at_func);
                }
                constexpr uint32_t kFullMask =
                    ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages;
                if (!cursor.has_attached_producers(node) && (orig.lock_mask & kFullMask) == 0u) {
                    cursor.emit("PlaceFunc:OutwardHoist", node, node.subgraph_id, base_delta,
                                "hoisted over-recomputed producer to ComputeRoot",
                                {ReplaceFuncSpecOp{node.topo_index, *root_tmpl, kFullMask}},
                                /*clear_compute_with=*/true, kFullMask, std::move(mutated));
                } else if (!has_simt && !orig.stages.empty()) {
                    propose_root_keep_loops_func(
                        cursor.out, "PlaceFunc:OutwardHoist", node, std::move(mutated),
                        /*parallelize_outermost=*/true, base_delta,
                        "hoisted over-recomputed producer to ComputeRoot while preserving nested producers",
                        /*clear_compute_with=*/true);
                }
            }
        }
    }

    // 3. InwardFusion (low recompute growth).
    const uint64_t prod_req = (std::max)(uint64_t{1}, metrics.points_required_at_production);
    if (!node.is_output && !node.is_extern && metrics.points_required_inwards > 0 &&
        static_cast<double>(metrics.points_required_inwards) <=
            stune.cegar_inward_max_growth * static_cast<double>(prod_req)) {
        if ((orig.placement == PlacementKind::ComputeAt ||
             orig.placement == PlacementKind::StoreAtComputeAt) &&
            !orig.compute_at_func.empty() && !orig.compute_at_var.empty()) {
            const FuncNode *cons_node = cursor.node_by_name(orig.compute_at_func);
            const FuncScheduleSpec *cons = cons_node ? cursor.spec_for(*cons_node) : nullptr;
            if (cons != nullptr) {
                for (const StageScheduleSpec &cst : cons->stages) {
                    const auto &rvars = cst.reorder_vars;
                    auto it = std::find(rvars.begin(), rvars.end(), orig.compute_at_var);
                    if (it == rvars.end() || it == rvars.begin()) {
                        continue;
                    }
                    std::string deeper_var;
                    for (auto cand_it = it - 1;; --cand_it) {
                        const LoopAnnotation ann = get_loop_annotation(cst, *cand_it);
                        const bool legal = ann != LoopAnnotation::Vectorize &&
                                           ann != LoopAnnotation::GPULane &&
                                           (!has_simt || ann != LoopAnnotation::GPUThread) &&
                                           !is_fused_source_var(cst, *cand_it);
                        if (legal) {
                            deeper_var = *cand_it;
                            break;
                        }
                        if (cand_it == rvars.begin()) {
                            break;
                        }
                    }
                    if (deeper_var.empty()) {
                        continue;
                    }
                    const std::string rationale =
                        "pushed compute_at inward to " + orig.compute_at_func + "." + deeper_var +
                        " to shrink working set with low recompute growth";
                    if (orig.placement == PlacementKind::StoreAtComputeAt &&
                        !orig.store_at_func.empty() && !orig.store_at_var.empty() &&
                        orig.store_at_var != deeper_var) {
                        propose_sliding_window_func(
                            cursor.out, "PlaceFunc:InwardFusion", node, node.subgraph_id,
                            orig.compute_at_func, orig.store_at_var, deeper_var,
                            orig.fold_storage ? orig.fold_storage->dim_var : std::string{},
                            orig.fold_storage ? orig.fold_storage->factor : 0, base_delta,
                            rationale, ScheduleLock::Placement, true);
                    } else {
                        MemoryType target_mem = orig.memory_type;
                        bool target_hoist = orig.hoist_storage;
                        if (!shared_scratch && target_mem != MemoryType::Stack &&
                            target_mem != MemoryType::Register && cons_node != nullptr) {
                            std::vector<int64_t> dbox;
                            uint64_t dbytes = 0;
                            if (compute_producer_box_at_loop(ctx, node, *cons_node, cst, deeper_var,
                                                             dbox, dbytes) &&
                                dbytes > 0 &&
                                dbytes <= tier_budget_bytes(ctx, MemoryTierId::CPUStack)) {
                                target_mem = MemoryType::Stack;
                                target_hoist = false;
                            }
                        }
                        propose_compute_at_func(cursor.out, "PlaceFunc:InwardFusion", node,
                                                node.subgraph_id, orig.compute_at_func, deeper_var,
                                                target_mem, target_hoist, base_delta, rationale,
                                                ScheduleLock::Placement, true);
                    }
                    break;
                }
            }
        } else if (orig.placement == PlacementKind::ComputeRoot &&
                   !is_hard_semantic_cut_node(node) && node.consumers.size() == 1 && !has_simt &&
                   cursor.is_unanchored(node)) {
            const std::string &cons_name = node.consumers[0];
            const FuncNode *cons_node = cursor.node_by_name(cons_name);
            const FuncScheduleSpec *cons = cons_node ? cursor.spec_for(*cons_node) : nullptr;
            if (cons && cons->placement != PlacementKind::ComputeInline && !cons->stages.empty() &&
                cons->stages[0].reorder_vars.size() >= 2) {
                const std::string &outer_var = cons->stages[0].reorder_vars.back();
                const LoopAnnotation ann = get_loop_annotation(cons->stages[0], outer_var);
                if (ann != LoopAnnotation::Vectorize &&
                    !is_fused_source_var(cons->stages[0], outer_var)) {
                    std::vector<EditOp> edits{make_compute_at_op(node.topo_index, cons_name,
                                                                 outer_var, orig.memory_type,
                                                                 /*hoist_storage=*/true)};
                    if (ann == LoopAnnotation::Parallel && !orig.has_lock(ScheduleLock::Stages)) {
                        for (StageScheduleSpec st_copy : orig.stages) {
                            bool mod = false;
                            for (LoopBinding &lb : st_copy.bindings) {
                                if (lb.annotation == LoopAnnotation::Parallel) {
                                    lb.annotation = LoopAnnotation::Serial;
                                    mod = true;
                                }
                            }
                            if (mod) {
                                edits.push_back(
                                    SetStagePlanOp{node.topo_index, std::move(st_copy)});
                            }
                        }
                    }
                    cursor.emit("PlaceFunc:InwardFusion", node, node.subgraph_id,
                                materialization_delta_ns(ctx, node.estimated_root_bytes),
                                "fused single-consumer root Func into " + cons_name + "." +
                                    outer_var + " to avoid full-buffer round-trip",
                                std::move(edits), /*clear_compute_with=*/true,
                                ScheduleLock::Placement, {node.name, cons_name});
                }
            }
        }
    }

    if (is_cegar_hard_cut(node)) {
        return;
    }

    // 4. LcaLadderStep.
    if (is_nested_placement(orig.placement) && !orig.compute_at_func.empty() &&
        !orig.compute_at_var.empty()) {
        const FuncNode *cons_node = cursor.node_by_name(orig.compute_at_func);
        if (const FuncScheduleSpec *cons = cons_node ? cursor.spec_for(*cons_node) : nullptr) {
            for (const StageScheduleSpec &cst : cons->stages) {
                const auto &rvars = cst.reorder_vars;
                auto it = std::find(rvars.begin(), rvars.end(), orig.compute_at_var);
                if (it == rvars.end()) {
                    continue;
                }
                const int cur_pos = static_cast<int>(std::distance(rvars.begin(), it));
                int outward_added = 0;
                for (int k = cur_pos + 1; k < static_cast<int>(rvars.size()) &&
                                          outward_added < ttune.max_lca_outward_steps;
                     ++k) {
                    const std::string &outer_v = rvars[k];
                    const LoopAnnotation ann = get_loop_annotation(cst, outer_v);
                    if (is_fused_source_var(cst, outer_v) || ann == LoopAnnotation::Vectorize ||
                        ann == LoopAnnotation::GPULane) {
                        continue;
                    }
                    if (has_simt && ann == LoopAnnotation::GPUBlock &&
                        std::any_of(rvars.begin(), rvars.begin() + k, [&](const std::string &v) {
                            return get_loop_annotation(cst, v) == LoopAnnotation::GPUBlock;
                        })) {
                        continue;
                    }
                    propose_compute_at_func(
                        cursor.out, "PlaceFunc:LcaLadderStep", node, node.subgraph_id,
                        orig.compute_at_func, outer_v,
                        shared_scratch ? MemoryType::GPUShared : MemoryType::Auto, !has_simt,
                        base_delta * 0.8,
                        "stepped compute_at outward along host ladder to " + orig.compute_at_func +
                            "." + outer_v,
                        ScheduleLock::Placement, true, true);
                    ++outward_added;
                }
                int inward_added = 0;
                for (int k = cur_pos - 1; k >= 0 && inward_added < ttune.max_lca_inward_steps;
                     --k) {
                    const std::string &inner_v = rvars[k];
                    const LoopAnnotation ann = get_loop_annotation(cst, inner_v);
                    if (is_fused_source_var(cst, inner_v) || ann == LoopAnnotation::Vectorize ||
                        ann == LoopAnnotation::GPULane || ann == LoopAnnotation::Unroll ||
                        (has_simt && ann == LoopAnnotation::GPUThread &&
                         (orig.memory_type == MemoryType::Register || node.stages.size() >= 2))) {
                        continue;
                    }
                    MemoryType target_mem = orig.memory_type;
                    if ((has_simt && ann == LoopAnnotation::GPUThread) ||
                        orig.memory_type == MemoryType::Stack ||
                        orig.memory_type == MemoryType::Register) {
                        target_mem = MemoryType::Auto;
                    }
                    propose_compute_at_func(cursor.out, "PlaceFunc:LcaLadderStep", node,
                                            node.subgraph_id, orig.compute_at_func, inner_v,
                                            target_mem, orig.hoist_storage, base_delta * 0.8,
                                            "stepped compute_at inward along host ladder to " +
                                                orig.compute_at_func + "." + inner_v,
                                            ScheduleLock::Placement, true, true);
                    ++inward_added;
                }
                break;
            }
        }
    }

    // 5. RootParallelFuse.
    if (orig.placement == PlacementKind::ComputeRoot) {
        const auto sites = collect_effective_read_sites(ctx.dag, cursor.base, node.topo_index);
        if (!sites.empty() && std::all_of(sites.begin(), sites.end(), [&](const auto &s) {
                return s.first == sites[0].first;
            })) {
            const FuncNode *cons_node = ctx.dag.node_at(sites[0].first);
            const FuncScheduleSpec *cons = cons_node ? cursor.spec_for(*cons_node) : nullptr;
            if (cons_node && cons && cons->placement != PlacementKind::ComputeInline &&
                !cons->stages.empty()) {
                const std::string &cons_name = cons_node->name;
                const auto &rvars = cons->stages[0].reorder_vars;
                std::string cand_v;
                if (has_simt) {
                    for (const std::string &v : rvars) {
                        if (get_loop_annotation(cons->stages[0], v) == hierarchy.grid_annotation) {
                            cand_v = v;
                            break;
                        }
                    }
                } else {
                    for (int k = static_cast<int>(rvars.size()) - 1; k >= 0; --k) {
                        if (get_loop_annotation(cons->stages[0], rvars[k]) ==
                            hierarchy.grid_annotation) {
                            cand_v = rvars[k];
                            break;
                        }
                    }
                }
                if (!cand_v.empty()) {
                    propose_compute_at_func(
                        cursor.out, "PlaceFunc:RootParallelFuse", node, node.subgraph_id, cons_name,
                        cand_v, shared_scratch ? MemoryType::GPUShared : MemoryType::Auto,
                        !has_simt, materialization_delta_ns(ctx, node.estimated_root_bytes),
                        "fused root Func at " + cons_name + "." + cand_v +
                            (shared_scratch ? " in GPUShared" : " per parallel strip"),
                        ScheduleLock::Placement, true);
                }
            }
        }
    }
}

uint64_t estimate_nested_scratch_bytes(const TacticContext &ctx, const FuncNode &pnode,
                                       const FuncScheduleSpec &pspec, const FuncNode &hnode,
                                       const FuncScheduleSpec &hspec) {
    if (ctx.estimate != nullptr) {
        if (const FuncEstimate *fe = ctx.estimate->find(pnode.topo_index);
            fe != nullptr && fe->alloc_bytes > 0) {
            return fe->alloc_bytes;
        }
    }
    if (hspec.stages.empty()) {
        return pspec.est_l2_bytes;
    }
    const std::string store_var =
        (pspec.placement == PlacementKind::StoreAtComputeAt && !pspec.store_at_var.empty()) ?
            pspec.store_at_var :
            pspec.compute_at_var;
    if (store_var.empty() || store_var == "__root") {
        return 0;
    }
    std::vector<int64_t> pbox;
    uint64_t bytes = 0;
    if (!compute_producer_box_at_loop(ctx, pnode, hnode, hspec.stages[0], store_var, pbox, bytes)) {
        return pspec.est_l2_bytes;
    }
    if (pspec.fold_storage.has_value() && pspec.fold_storage->factor > 0) {
        for (size_t d = 0; d < pnode.root_bounds.size() && d < pbox.size(); ++d) {
            if (pnode.root_bounds[d].var == pspec.fold_storage->dim_var &&
                pbox[d] > pspec.fold_storage->factor) {
                bytes = (bytes * static_cast<uint64_t>(pspec.fold_storage->factor) +
                         static_cast<uint64_t>(pbox[d]) - 1) /
                        static_cast<uint64_t>(pbox[d]);
                break;
            }
        }
    }
    return bytes;
}

void decide_fast_heap_subtile(const DecisionCursor &cursor, const std::vector<int> &sink) {
    const TacticContext &ctx = cursor.ctx;
    if (ctx.hw_model.hierarchy.has_simt_workgroups()) {
        return;
    }
    const uint64_t fast_heap_cap = tier_budget_bytes(ctx, MemoryTierId::ThreadFastHeap);
    const uint64_t stack_cap = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    if (fast_heap_cap == 0) {
        return;
    }

    for (const FuncNode &pnode : ctx.dag.nodes) {
        if (pnode.is_output || is_extern_func(pnode) ||
            (ctx.target_subgraph_id >= 0 && pnode.subgraph_id != ctx.target_subgraph_id)) {
            continue;
        }
        const FuncScheduleSpec *pspec = cursor.spec_for(pnode);
        if (!pspec || !is_nested_placement(pspec->placement) ||
            (pspec->memory_type != MemoryType::Auto && pspec->memory_type != MemoryType::Heap) ||
            pspec->async_producer || pspec->has_lock(ScheduleLock::Placement) ||
            !cursor.is_unanchored(pnode)) {
            continue;
        }

        const FuncNode *hnode = cursor.node_by_name(pspec->compute_at_func);
        const FuncScheduleSpec *hspec = hnode ? cursor.spec_for(*hnode) : nullptr;
        if (!hnode || !hspec || hspec->placement == PlacementKind::ComputeInline ||
            hspec->stages.empty()) {
            continue;
        }
        const std::string store_var =
            (pspec->placement == PlacementKind::StoreAtComputeAt && !pspec->store_at_var.empty()) ?
                pspec->store_at_var :
                pspec->compute_at_var;
        if (store_var.empty() || store_var == "__root") {
            continue;
        }

        const SimulatedStage hsim = simulate_stage_loops(*hnode, ctx.trace, hspec->stages[0]);
        if (!hsim.valid || hsim.inner_to_outer.empty()) {
            continue;
        }
        int store_pos = -1;
        int comp_pos = -1;
        int outer_par_pos = -1;
        for (int k = 0; k < static_cast<int>(hsim.inner_to_outer.size()); ++k) {
            if (hsim.inner_to_outer[k].var == store_var) {
                store_pos = k;
            }
            if (hsim.inner_to_outer[k].var == pspec->compute_at_var) {
                comp_pos = k;
            }
            if (hsim.inner_to_outer[k].annotation == LoopAnnotation::Parallel) {
                outer_par_pos = k;
            }
        }
        bool inside_parallel = (store_pos >= 0 && outer_par_pos >= store_pos);
        if (!inside_parallel && hspec->placement != PlacementKind::ComputeRoot &&
            hnode->topo_index >= 0 && hnode->topo_index < static_cast<int>(sink.size())) {
            const int r_idx = sink[hnode->topo_index];
            if (r_idx >= 0 && static_cast<size_t>(r_idx) < cursor.base.funcs.size()) {
                const FuncScheduleSpec &rspec = cursor.base.funcs[r_idx];
                inside_parallel = std::any_of(
                    rspec.stages.begin(), rspec.stages.end(), [](const StageScheduleSpec &st) {
                        return std::any_of(st.bindings.begin(), st.bindings.end(),
                                           [](const LoopBinding &lb) {
                                               return lb.annotation == LoopAnnotation::Parallel;
                                           });
                    });
            }
        }
        if (!inside_parallel || comp_pos < 0) {
            continue;
        }

        const uint64_t cur_scratch =
            estimate_nested_scratch_bytes(ctx, pnode, *pspec, *hnode, *hspec);
        if (cur_scratch <= fast_heap_cap) {
            continue;
        }
        const double delta = tier_staging_delta_ns(ctx, cur_scratch, 2.5);

        int yi_pos = -1;
        for (int k = comp_pos - 1; k >= 0; --k) {
            const SimulatedLoop &sl = hsim.inner_to_outer[k];
            if (sl.annotation == LoopAnnotation::Vectorize) {
                break;
            }
            if (!sl.is_rvar && sl.annotation == LoopAnnotation::Serial &&
                !is_fused_source_var(hspec->stages[0], sl.var)) {
                yi_pos = k;
                break;
            }
        }
        bool emitted_row_promote = false;
        if (yi_pos >= 0) {
            const std::string &yi_var = hsim.inner_to_outer[yi_pos].var;
            std::vector<int64_t> rbox;
            uint64_t rbytes = 0;
            if (compute_producer_box_at_loop(ctx, pnode, *hnode, hspec->stages[0], yi_var, rbox,
                                             rbytes) &&
                (rbox.size() < 2 || rbox[1] <= 4) && rbytes > 0 && rbytes <= fast_heap_cap &&
                rbytes < cur_scratch) {
                cursor.emit(
                    "PlaceFunc:FastHeapSubtile", pnode, hnode->subgraph_id, delta,
                    "promoted row-local scratch (" + format_bytes(static_cast<double>(rbytes)) +
                        " <= " + format_bytes(static_cast<double>(fast_heap_cap)) +
                        " fast-heap cap) to " + hnode->name + "." + yi_var + " with hoist_storage",
                    {make_compute_at_op(pnode.topo_index, hnode->name, yi_var, MemoryType::Auto,
                                        /*hoist_storage=*/true,
                                        /*retile_after=*/true, /*retile_gpu_shared=*/false,
                                        FusionDepth::SlidingRing, rbox)},
                    /*clear_compute_with=*/false, ScheduleLock::Placement | ScheduleLock::Stages,
                    {pnode.name, hnode->name});
                emitted_row_promote = true;

                if (rbytes <= stack_cap && !pspec->has_lock(ScheduleLock::Storage)) {
                    std::vector<EditOp> stack_edits{
                        make_compute_at_op(pnode.topo_index, hnode->name, yi_var, MemoryType::Stack,
                                           /*hoist_storage=*/false,
                                           /*retile_after=*/true, /*retile_gpu_shared=*/false,
                                           FusionDepth::InnerSubtileComputeAt, rbox)};
                    append_stack_tile_bounds(pnode, rbox, /*force_dim0_fallback=*/false,
                                             stack_edits);
                    cursor.emit(
                        "PlaceFunc:FastHeapSubtile", pnode, hnode->subgraph_id, delta * 1.15,
                        "promoted row-local scratch (" + format_bytes(static_cast<double>(rbytes)) +
                            " <= " + format_bytes(static_cast<double>(stack_cap)) +
                            " Stack cap) to " + hnode->name + "." + yi_var + " in Stack",
                        std::move(stack_edits), /*clear_compute_with=*/false,
                        ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
                        {pnode.name, hnode->name});
                }
            }
        }

        if (hspec->placement != PlacementKind::ComputeRoot ||
            hspec->has_lock(ScheduleLock::Stages) || hspec->has_lock(ScheduleLock::SplitFactors) ||
            hnode->root_bounds.empty()) {
            continue;
        }
        const StageScheduleSpec &hst0 = hspec->stages[0];
        const std::string &x_var = hnode->root_bounds[0].var;
        const int64_t ext_x = hnode->root_bounds[0].extent_est;
        const int h_vec = (std::max)(2, natural_vector_lanes(*hnode, ctx.hw_model.raw_profile));
        if (ext_x < static_cast<int64_t>(h_vec) * 4) {
            continue;
        }

        const SplitDirective *vec_sp = nullptr;
        for (const SplitDirective &sp : hst0.splits) {
            if (!sp.is_rvar && sp.old_var == x_var &&
                get_loop_annotation(hst0, sp.inner_var) == LoopAnnotation::Vectorize &&
                !is_fused_source_var(hst0, sp.outer_var) &&
                !is_var_referenced_externally(cursor.base, hnode->name, sp.outer_var)) {
                vec_sp = &sp;
                break;
            }
        }
        if (vec_sp == nullptr) {
            continue;
        }

        const uint64_t target_cap = !pspec->has_lock(ScheduleLock::Storage) ?
                                        (std::min)(stack_cap, fast_heap_cap) :
                                        fast_heap_cap;
        const double shrink_ratio = static_cast<double>(target_cap) /
                                    static_cast<double>((std::max<uint64_t>)(1, cur_scratch));
        const int v_f = (std::max)(1, vec_sp->factor);
        const int raw_tile = static_cast<int>(
            std::floor(static_cast<double>(ext_x) * std::clamp(shrink_ratio * 0.85, 0.03125, 0.5)));
        const int scratch_tile = (std::max)(v_f * 2, (raw_tile / v_f) * v_f);
        const int sub_mult = scratch_tile / v_f;
        if (sub_mult < 2 || ext_x < static_cast<int64_t>(scratch_tile) * 2) {
            continue;
        }

        StageScheduleSpec sub_hst = hst0;
        const std::string sub_outer = "pg_fhs_xo";
        split_loop_in_place(sub_hst, vec_sp->outer_var, sub_outer, "pg_fhs_xi", sub_mult,
                            TailStrategy::GuardWithIf, /*is_rvar=*/false);
        for (LoopBinding &lb : sub_hst.bindings) {
            if (lb.var == vec_sp->outer_var && lb.annotation == LoopAnnotation::Parallel) {
                lb.var = sub_outer;
            }
        }
        if (!emitted_row_promote) {
            auto it_sub =
                std::find(sub_hst.reorder_vars.begin(), sub_hst.reorder_vars.end(), sub_outer);
            auto it_anc = std::find(sub_hst.reorder_vars.begin(), sub_hst.reorder_vars.end(),
                                    pspec->compute_at_var);
            if (it_sub != sub_hst.reorder_vars.end() && it_anc != sub_hst.reorder_vars.end() &&
                it_sub + 1 < it_anc) {
                const std::string mv_var = *it_sub;
                sub_hst.reorder_vars.erase(it_sub);
                auto it_ins = std::find(sub_hst.reorder_vars.begin(), sub_hst.reorder_vars.end(),
                                        pspec->compute_at_var);
                sub_hst.reorder_vars.insert(it_ins, mv_var);
            }
        }

        std::vector<int64_t> sub_pbox;
        uint64_t sub_bytes = 0;
        if (!compute_producer_box_at_loop(ctx, pnode, *hnode, sub_hst, sub_outer, sub_pbox,
                                          sub_bytes) ||
            sub_bytes == 0 || sub_bytes > fast_heap_cap || sub_bytes >= cur_scratch) {
            continue;
        }

        const bool use_stack = (sub_bytes <= stack_cap && !pspec->has_lock(ScheduleLock::Storage));
        SetStagePlanOp host_plan_op;
        host_plan_op.func_idx = hnode->topo_index;
        host_plan_op.plan = std::move(sub_hst);
        host_plan_op.tile_x = scratch_tile;
        host_plan_op.check_split_factors_lock = true;

        std::vector<EditOp> sub_edits{
            std::move(host_plan_op),
            make_compute_at_op(pnode.topo_index, hnode->name, sub_outer,
                               use_stack ? MemoryType::Stack : MemoryType::Auto,
                               /*hoist_storage=*/!use_stack, /*retile_after=*/true,
                               /*retile_gpu_shared=*/false, FusionDepth::InnerSubtileComputeAt,
                               sub_pbox)};
        if (use_stack) {
            append_stack_tile_bounds(pnode, sub_pbox, /*force_dim0_fallback=*/true, sub_edits);
        }
        cursor.emit(
            "PlaceFunc:FastHeapSubtile", pnode, hnode->subgraph_id, delta * (use_stack ? 1.2 : 1.0),
            "subtiled " + hnode->name + "." + x_var + " into " + std::to_string(scratch_tile) +
                "-element scratch tiles (" + format_bytes(static_cast<double>(sub_bytes)) +
                " <= " + format_bytes(static_cast<double>(use_stack ? stack_cap : fast_heap_cap)) +
                (use_stack ? " Stack)" : " fast-heap)"),
            std::move(sub_edits), /*clear_compute_with=*/true,
            ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages |
                ScheduleLock::SplitFactors,
            {pnode.name, hnode->name});
    }
}

}  // namespace

void make_topology_proposals(const TacticContext &ctx, const ScheduleTree &base_tree,
                             std::vector<Proposal> &out) {
    const DecisionCursor cursor{ctx, base_tree, out, ctx.missed_log, DecisionStage::Topology};
    const std::vector<int> sink = root_host_indices(ctx.dag, base_tree);

    const bool want_seed = ctx.wants_seed();
    const bool want_cegar = ctx.wants_cegar();

    if (ctx.matches_triggers(kFuseSubgraphTriggers)) {
        const bool want_vertical =
            want_seed &&
            ((ctx.active_triggers & (TacticTrigger::Seed | TacticTrigger::GroupMerge)) != 0u ||
             (ctx.active_triggers & TacticTrigger::PhaseMask) == 0u);
        const bool want_siblings =
            (ctx.active_triggers & (TacticTrigger::Seed | TacticTrigger::LaunchBound |
                                    TacticTrigger::MemoryBound | TacticTrigger::CegarPhase)) != 0u;
        if (want_vertical) {
            decide_subgraph_vertical_fusion(cursor);
        }
        if (want_siblings) {
            decide_sibling_fusion(cursor);
        }
    }

    if (ctx.matches_triggers(kPlaceFuncTriggers)) {
        decide_fast_heap_subtile(cursor, sink);
    }

    if (want_seed && ctx.matches_triggers(kPlaceFuncTriggers)) {
        decide_seed_group_merge(cursor, sink);
        if (want_cegar) {
            for (const FuncNode &node : ctx.dag.nodes) {
                if ((ctx.target_subgraph_id < 0 || node.subgraph_id == ctx.target_subgraph_id) &&
                    node.prefer_inline) {
                    const FuncScheduleSpec *orig = cursor.spec_for(node);
                    if (orig && orig->placement != PlacementKind::ComputeInline &&
                        !orig->has_lock(ScheduleLock::Placement)) {
                        propose_inline_func(
                            out, "PlaceFunc:RecomputeOrStore", node,
                            node.recompute_ns - node.materialize_ns,
                            "inlined producer because recomputing is analytically cheaper than root materialization");
                    }
                }
            }
        }
    }

    if (want_seed && ctx.matches_triggers(kSplitConsumersTriggers)) {
        const PipelineWork pwork = compute_pipeline_work(ctx.dag);
        std::set<std::pair<std::string, std::string>> sparse_gather_edges;
        for (const GatherWork &gw : pwork.gathers) {
            if (gw.points_if_recomputed < gw.points_at_root) {
                sparse_gather_edges.emplace(gw.producer, gw.consumer);
            }
        }
        decide_seed_split_consumers(cursor, sink, sparse_gather_edges);
    }

    if (want_seed && ctx.matches_triggers(kSchedulePyramidTriggers)) {
        decide_pyramid_octave_schedules(cursor);
    }

    if (want_cegar) {
        const bool cegar_place = ctx.matches_triggers(kPlaceFuncTriggers);
        const bool cegar_split = ctx.matches_triggers(kSplitConsumersTriggers);
        if (cegar_place || cegar_split) {
            for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
                if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                    continue;
                }
                const FuncNode &node = ctx.dag.nodes[b_idx];
                if (cegar_place) {
                    if (const FuncScheduleSpec *orig = cursor.spec_for(node)) {
                        decide_cegar_placement(cursor, node, *orig);
                    }
                }
                if (cegar_split) {
                    decide_cegar_soft_cut_clones(cursor, node, sink);
                }
            }
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
