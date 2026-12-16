#include "proposals/FusionProposals.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "estimates/Estimates.h"
#include "proposals/Builders.h"
#include "schedule/Simulation.h"
#include "synthesis/Legalize.h"
#include "synthesis/StorageGPU.h"
#include "synthesis/Tiling.h"
#include "tactics/TacticSupport.h"

#include <algorithm>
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

bool is_transpose_of_sequential_scan(const FuncGraphInfo &dag, const FuncNode &node) {
    if (!any_stage(node, [](const StageAnalysis &sa) { return sa.has_transposed_access; })) {
        return false;
    }
    for (const std::string &pname : node.producers) {
        const FuncNode *pnode = dag.find_node(pname);
        if (pnode != nullptr &&
            any_stage(*pnode, [](const StageAnalysis &sa) { return sa.has_sequential_self_dep; })) {
            return true;
        }
    }
    return false;
}

bool is_gather_feeding_higher_rank(const FuncGraphInfo &dag, const FuncNode &node) {
    const bool has_incoming_gather = std::any_of(
        node.incoming_edges.begin(), node.incoming_edges.end(),
        [](const EdgeFootprint &ef) { return ef.has_data_dependent_gather; });
    if (!has_incoming_gather) {
        return false;
    }
    for (const std::string &cname : node.consumers) {
        const FuncNode *cn = dag.find_node(cname);
        if (cn != nullptr && cn->root_bounds.size() > node.root_bounds.size()) {
            return true;
        }
    }
    return false;
}

bool is_blocking_resample_edge(const EdgeFootprint &ef, bool is_gpu) {
    if (ef.is_downsample) {
        return true;
    }
    if (!ef.is_upsample) {
        return false;
    }
    if (!is_gpu || ef.call_site_count >= 2) {
        return true;
    }
    return std::any_of(ef.stencil_span_per_dim.begin(), ef.stencil_span_per_dim.end(),
                       [](int64_t sp) { return sp >= 2; });
}

bool has_blocking_resample_out(const FuncGraphInfo &dag, const FuncNode &n, bool is_gpu) {
    for (const std::string &cname : n.consumers) {
        const FuncNode *cn = dag.find_node(cname);
        if (!cn) {
            continue;
        }
        for (const EdgeFootprint &ef : cn->incoming_edges) {
            if (ef.producer_name == n.name && is_blocking_resample_edge(ef, is_gpu)) {
                return true;
            }
        }
    }
    return false;
}

int64_t compute_effective_stencil_area(const FuncGraphInfo &dag,
                                       const FuncNode &node,
                                       const std::vector<std::pair<int, int>> &read_sites,
                                       const std::set<int> &sg_set,
                                       bool is_gpu,
                                       bool preserve_gpu_hubs) {
    int64_t area = max_outgoing_stencil_span(dag, node, 0) * max_outgoing_stencil_span(dag, node, 1);
    if (is_gpu && preserve_gpu_hubs) {
        return area;
    }
    for (const auto &[c_idx, _] : read_sites) {
        if (c_idx < 0 || static_cast<size_t>(c_idx) >= dag.nodes.size() || sg_set.count(c_idx) == 0) {
            continue;
        }
        const FuncNode &cnode = dag.nodes[static_cast<size_t>(c_idx)];
        const std::vector<int64_t> unit_box(cnode.root_bounds.size(), 1);
        const std::vector<int64_t> ebox = compute_exact_producer_box_extents(dag, node, cnode, unit_box);
        int64_t site_area = 1;
        for (size_t d = 0; d < ebox.size() && d < 2; ++d) {
            site_area *= (std::max<int64_t>)(1, ebox[d]);
        }
        area = (std::max)(area, site_area);
    }
    return area;
}

bool blocks_transitive_stencil_chain(const FuncGraphInfo &dag,
                                     const ScheduleTree &cand,
                                     const FuncNode &node,
                                     int64_t stencil_area,
                                     bool is_gpu,
                                     const TacticsConfig &ttune) {
    if (stencil_area < ttune.multi_consumer_stencil_min_area &&
        !has_blocking_resample_out(dag, node, is_gpu)) {
        return false;
    }
    for (const std::string &cname : node.consumers) {
        const FuncNode *cn = dag.find_node(cname);
        if (!cn) {
            continue;
        }
        if (is_gpu) {
            const FuncScheduleSpec *cs = cand.find_func(cname);
            if (cs != nullptr && cs->placement == PlacementKind::ComputeRoot) {
                continue;
            }
        }
        const int64_t cons_area =
            max_outgoing_stencil_span(dag, *cn, 0) * max_outgoing_stencil_span(dag, *cn, 1);
        if (cons_area >= 2 || has_blocking_resample_out(dag, *cn, is_gpu)) {
            return true;
        }
    }
    return false;
}

bool is_preserved_gpu_hub(const FuncGraphInfo &dag,
                          const FuncNode &node,
                          const std::vector<std::pair<int, int>> &read_sites,
                          int total_call_sites,
                          int64_t stencil_area,
                          int64_t alu,
                          const TacticsConfig &ttune) {
    const bool has_incoming_stencil = std::any_of(
        node.incoming_edges.begin(), node.incoming_edges.end(), [](const EdgeFootprint &ef) {
            const int64_t sx = ef.stencil_span_per_dim.size() >= 1 ? ef.stencil_span_per_dim[0] : 1;
            const int64_t sy = ef.stencil_span_per_dim.size() >= 2 ? ef.stencil_span_per_dim[1] : 1;
            return sx > 1 || sy > 1 || ef.is_downsample;
        });
    bool has_cross_channel_out = false;
    for (const std::string &cname : node.consumers) {
        const FuncNode *cn = dag.find_node(cname);
        if (!cn) {
            continue;
        }
        for (const EdgeFootprint &ef : cn->incoming_edges) {
            if (ef.producer_name != node.name) {
                continue;
            }
            for (size_t d = 2; d < ef.stencil_span_per_dim.size(); ++d) {
                if (ef.stencil_span_per_dim[d] > 1) {
                    has_cross_channel_out = true;
                    break;
                }
            }
        }
    }
    const bool high_fanout_hub =
        (static_cast<int>(node.consumers.size()) >= ttune.shared_hub_min_consumers);
    const bool multi_call_hub =
        (total_call_sites >= ttune.shared_hub_min_consumers &&
         ((stencil_area > 1 && has_incoming_stencil) || has_cross_channel_out ||
          alu >= ttune.gpu_inline_small_alu_ops));
    return (node.consumers.size() >= 2 || read_sites.size() >= 2 || multi_call_hub) &&
           (stencil_area > 1 || high_fanout_hub || multi_call_hub ||
            (read_sites.size() == 1 && alu >= ttune.gpu_inline_small_alu_ops / 2));
}

bool should_inline_in_lattice(const FuncGraphInfo &dag,
                              const ScheduleTree &cand,
                              const FuncNode &node,
                              const std::vector<std::pair<int, int>> &read_sites,
                              const std::set<int> &sg_set,
                              const HardwareModel &hw_model,
                              const TuningConfig &tuning,
                              bool allow_inline,
                              bool preserve_gpu_hubs = false) {
    const GrammarConfig &gtune = tuning.grammar;
    const TacticsConfig &ttune = tuning.tactics;
    const bool is_gpu = hw_model.caps.is_gpu;
    if (!can_inline_func(node)) {
        return false;
    }
    const int64_t alu = total_node_alu_ops(node);
    if (is_sparse_work_reducing_producer(dag, node, gtune.sparse_inline_max_work_ratio)) {
        return true;
    }
    if (is_gpu && read_sites.size() <= 2 && num_func_stages(node) == 1 &&
        alu <= gtune.max_inlined_ast_ops &&
        static_cast<uint64_t>((std::max<int64_t>)(0, node.estimated_root_bytes)) >=
            gtune.large_gpu_table_inline_bytes) {
        return true;
    }
    if (any_outgoing_edge_has_gather(dag, node) ||
        (!is_gpu && is_transpose_of_sequential_scan(dag, node)) ||
        is_gather_feeding_higher_rank(dag, node)) {
        return false;
    }

    const int boundary_cap = (std::max)(24, gtune.max_inlined_ast_ops / 2);
    const bool is_ext_cut_boundary_wrap =
        node.has_boundary_clamp_select && node.stages.size() == 1 && node.consumers.size() == 1 &&
        node.stages[0].ops.loads == 1 && node.stages[0].ops.float_ops == 0 &&
        alu <= boundary_cap && !node.producers.empty() &&
        std::all_of(node.producers.begin(), node.producers.end(), [&](const std::string &pn) {
            const FuncNode *p = dag.find_node(pn);
            return p != nullptr &&
                   (p->is_structural_cut || p->has_boundary_clamp_select ||
                    (p->is_wrapper && p->producers.empty()));
        });
    if (!allow_inline) {
        if (is_gpu && (is_pure_input_boundary_wrapper(dag, node, alu, boundary_cap) ||
                       is_ext_cut_boundary_wrap)) {
            return true;
        }
        return node.is_wrapper && node.producers.empty() && !node.has_boundary_clamp_select;
    }
    if ((node.is_wrapper && node.producers.empty()) ||
        is_pure_input_boundary_wrapper(dag, node, alu, boundary_cap) ||
        is_ext_cut_boundary_wrap ||
        is_zero_alu_alias(dag, node, /*allow_gpu_shared_hub_producer=*/preserve_gpu_hubs && is_gpu)) {
        return true;
    }

    const int64_t stencil_area =
        compute_effective_stencil_area(dag, node, read_sites, sg_set, is_gpu, preserve_gpu_hubs);
    if (blocks_transitive_stencil_chain(dag, cand, node, stencil_area, is_gpu, ttune)) {
        return false;
    }
    int total_call_sites = 0;
    for (const std::string &cname : node.consumers) {
        if (const FuncNode *cn = dag.find_node(cname)) {
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name == node.name) {
                    total_call_sites += (std::max)(1, ef.call_site_count);
                }
            }
        }
    }
    if (num_func_stages(node) == 1 && node.consumers.size() == 1 &&
        alu <= gtune.max_inlined_ast_ops) {
        if (const FuncNode *cn = dag.find_node(node.consumers[0]);
            cn != nullptr &&
            any_stage(*cn, [](const StageAnalysis &sa) { return sa.rvar_mux_branch_factor >= 2; })) {
            return true;
        }
    }
    if (preserve_gpu_hubs && is_gpu &&
        is_preserved_gpu_hub(dag, node, read_sites, total_call_sites, stencil_area, alu, ttune)) {
        return false;
    }

    const bool pw = (all_outgoing_edges_pointwise(dag, node) ||
                     (is_gpu && !has_blocking_resample_out(dag, node, is_gpu) && total_call_sites == 1)) &&
                    (stencil_area <= 1);
    const int pw_max_fanout = is_gpu ? gtune.inline_max_fanout : 1;
    if (static_cast<int>(read_sites.size()) <= pw_max_fanout && pw &&
        alu <= gtune.max_inlined_ast_ops) {
        return true;
    }
    if (!is_gpu && stencil_area >= ttune.multi_consumer_stencil_min_area &&
        read_sites.size() >= 2 && alu > ttune.multi_consumer_stencil_inline_max_alu) {
        return false;
    }

    const int64_t small_alu_cap =
        is_gpu ? (std::max<int64_t>)(ttune.gpu_inline_small_alu_ops, gtune.inline_small_alu_ops) :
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
            std::set<int> distinct_hosts;
            for (const auto &[c_idx, _] : read_sites) {
                const int h = (c_idx >= 0 && static_cast<size_t>(c_idx) < sinks.size() &&
                               sinks[static_cast<size_t>(c_idx)] >= 0) ?
                                  sinks[static_cast<size_t>(c_idx)] :
                                  c_idx;
                distinct_hosts.insert(h);
            }
            eff_fanout = static_cast<int>(distinct_hosts.size());
        }
        if (eff_fanout <= gtune.inline_max_fanout) {
            return true;
        }
    }
    return node.prefer_inline;
}

bool try_fuse_gpu_producer_in_lattice(const TacticContext &ctx,
                                      ScheduleTree &cand,
                                      int idx,
                                      const FuncNode &node,
                                      int common_host,
                                      const FuncNode &hnode,
                                      const FuncScheduleSpec &hspec,
                                      const std::vector<std::pair<int, int>> &read_sites,
                                      const std::string &outer_var,
                                      const std::string &inner_var,
                                      const std::vector<int64_t> &pbox,
                                      SharedMemoryLivenessArena &shared_arena) {
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const uint64_t reg_cap = static_cast<uint64_t>((std::max)(16, ctx.tuning.grammar.gpu_thread_local_max_bytes));
    const bool direct_to_host = (read_sites.size() == 1 && read_sites[0].first == common_host);
    const bool is_boundary_wrap = is_pure_input_boundary_wrapper(
        ctx.dag, node, total_node_alu_ops(node), (std::max)(24, ctx.tuning.grammar.max_inlined_ast_ops / 2));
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
            const bool is_scatter = any_stage(node, [](const StageAnalysis &sa) {
                return sa.has_scatter_store;
            });
            if (thread_private && is_scatter) {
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
                FuncScheduleSpec &ps = cand.funcs[static_cast<size_t>(idx)];
                ps.bound_extents.clear();
                const std::vector<std::string> pargs = get_pure_storage_args(node);
                for (size_t d = 0; d < pargs.size() && d < tbox.size(); ++d) {
                    if (tbox[d] >= 1 && tbox[d] <= ttune.max_register_bound_extent) {
                        ps.bound_extents.push_back(BoundExtentSpec{pargs[d], static_cast<int>(tbox[d])});
                    }
                }
                GPUCandidateConfig reg_gcfg;
                reg_gcfg.lattice_level = FusionDepth::InnerSubtileComputeAt;
                apply_stage_schedules(ps, node, ctx.trace, ctx.target,
                                      ctx.hw_model.raw_profile, CPUCandidateConfig{},
                                      reg_gcfg, ctx.tuning.grammar, &tbox);
                return true;
            }
        }
    }

    const int death = compute_gpu_shared_death_step(ctx.dag, cand, common_host, idx, read_sites);
    const int raw_align_m = compute_coprime_stride_modulus(
        node, pbox, /*is_gpu_shared=*/true, 1, ctx.hw_model.raw_profile, ctx.tuning.grammar);
    const int align_m = (raw_align_m > 1 && (raw_align_m & (raw_align_m - 1)) == 0) ? raw_align_m : 0;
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

    GPUCandidateConfig sh_gcfg;
    sh_gcfg.bx = ttune.shared_merge_block_x;
    sh_gcfg.by = ttune.shared_merge_block_y;
    const auto [hbx, hby] = extract_effective_gpu_threads(hspec, sh_gcfg);
    sh_gcfg.bx = hbx;
    sh_gcfg.by = hby;
    for (const StageScheduleSpec &hst : hspec.stages) {
        for (const LoopBinding &lb : hst.bindings) {
            if (lb.annotation == LoopAnnotation::GPULane) {
                sh_gcfg.use_gpu_lanes = true;
                break;
            }
        }
        if (sh_gcfg.use_gpu_lanes) {
            break;
        }
    }
    if (hspec.tile_x >= hbx * 2 && hbx > 0 && !pbox.empty() && pbox[0] >= hbx * 2) {
        const int hcx = hspec.tile_x / hbx;
        if (hcx >= 2 && hcx <= ctx.tuning.grammar.max_register_tile_dim) {
            sh_gcfg.coarsen_x = hcx;
        }
    }
    apply_stage_schedules(cand.funcs[static_cast<size_t>(idx)], node, ctx.trace,
                          ctx.target, ctx.hw_model.raw_profile, CPUCandidateConfig{},
                          sh_gcfg, ctx.tuning.grammar, &pbox);
    if (align_m > 1 && !node.root_bounds.empty()) {
        set_storage_layout(cand, idx, {}, node.root_bounds[0].var, align_m);
    }
    shared_arena.reserve(common_host, idx, death, aligned_bytes);
    return true;
}

bool try_fuse_cpu_zero_halo_multistage(const TacticContext &ctx,
                                       ScheduleTree &cand,
                                       int idx,
                                       const FuncNode &node,
                                       int common_host,
                                       const FuncNode &hnode,
                                       const FuncScheduleSpec &hspec,
                                       const std::vector<std::pair<int, int>> &read_sites,
                                       const std::string &inner_var,
                                       uint64_t eff_ring_bytes,
                                       uint64_t stack_budget,
                                       uint64_t l2_budget,
                                       std::vector<uint64_t> &active_l2) {
    if (read_sites.size() != 1 || any_outgoing_edge_has_gather(ctx.dag, node)) {
        return false;
    }
    const int64_t sx = max_outgoing_stencil_span(ctx.dag, node, 0);
    const int64_t sy = max_outgoing_stencil_span(ctx.dag, node, 1);

    if (sx <= 1 && sy <= 1) {
        const bool has_inv_ctrl = any_stage(node, [](const StageAnalysis &sa) {
            return sa.has_pure_invariant_rvar_control;
        });
        if (has_inv_ctrl) {
            if (const auto rfp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], inner_var)) {
                const std::vector<int64_t> rbox =
                    compute_exact_producer_box_extents(ctx.dag, node, hnode, rfp->pure_box);
                const uint64_t rbytes = compute_box_bytes(node, rbox);
                if (rbytes > 0 && rbytes <= stack_budget &&
                    place_compute_at(cand, ctx.dag, idx, hnode.name, inner_var,
                                     MemoryType::Stack, /*hoist_storage=*/false)) {
                    retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                                    FusionDepth::SlidingRing, &rbox);
                    active_l2[static_cast<size_t>(common_host)] += rbytes;
                    return true;
                }
            }
        }
        const SimulatedStage hsim = simulate_stage_loops(hnode, ctx.trace, hspec.stages[0]);
        std::string xo_var;
        bool below_inner = false;
        for (int k = static_cast<int>(hsim.inner_to_outer.size()) - 1; hsim.valid && k >= 0; --k) {
            const SimulatedLoop &sl = hsim.inner_to_outer[static_cast<size_t>(k)];
            if (sl.var == inner_var) {
                below_inner = true;
                continue;
            }
            if (below_inner && !sl.is_rvar && sl.annotation == LoopAnnotation::Serial &&
                sl.var.find("pg_xo") == 0) {
                xo_var = sl.var;
                break;
            }
        }
        if (!xo_var.empty()) {
            if (const auto xfp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], xo_var)) {
                const std::vector<int64_t> xbox =
                    compute_exact_producer_box_extents(ctx.dag, node, hnode, xfp->pure_box);
                const uint64_t xbytes = compute_box_bytes(node, xbox);
                if (xbytes > 0 && xbytes <= stack_budget &&
                    place_compute_at(cand, ctx.dag, idx, hnode.name, xo_var,
                                     MemoryType::Stack, /*hoist_storage=*/false)) {
                    retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                                    FusionDepth::InnerSubtileComputeAt, &xbox);
                    active_l2[static_cast<size_t>(common_host)] += xbytes;
                    return true;
                }
            }
        }
    }

    if (sy <= 1 && active_l2[static_cast<size_t>(common_host)] + eff_ring_bytes > l2_budget) {
        if (const auto rfp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], inner_var)) {
            const std::vector<int64_t> rbox =
                compute_exact_producer_box_extents(ctx.dag, node, hnode, rfp->pure_box);
            const uint64_t rbytes = compute_box_bytes(node, rbox);
            if (rbytes > 0 && rbytes < eff_ring_bytes &&
                active_l2[static_cast<size_t>(common_host)] + rbytes <= l2_budget) {
                const MemoryType rmem = (rbytes <= stack_budget) ? MemoryType::Stack : MemoryType::Auto;
                if (place_compute_at(cand, ctx.dag, idx, hnode.name, inner_var,
                                     rmem, /*hoist_storage=*/false)) {
                    retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                                    FusionDepth::SlidingRing, &rbox);
                    active_l2[static_cast<size_t>(common_host)] += rbytes;
                    return true;
                }
            }
        }
    }
    return false;
}

bool try_fuse_cpu_sliding_ring(const TacticContext &ctx,
                               ScheduleTree &cand,
                               int idx,
                               const FuncNode &node,
                               int common_host,
                               const FuncNode &hnode,
                               const FuncScheduleSpec &hspec,
                               const std::vector<std::pair<int, int>> &read_sites,
                               const std::string &outer_var,
                               const std::string &inner_var,
                               const std::vector<int64_t> &pbox,
                               uint64_t pbox_bytes,
                               uint64_t stack_budget,
                               uint64_t l2_budget,
                               std::vector<uint64_t> &active_l2) {
    int64_t req_span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
    if (const auto inner_fp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], inner_var)) {
        for (const auto &[c_idx, _] : read_sites) {
            if (c_idx < 0 || static_cast<size_t>(c_idx) >= ctx.dag.nodes.size()) {
                continue;
            }
            const FuncNode &cnode = ctx.dag.nodes[static_cast<size_t>(c_idx)];
            const std::vector<int64_t> ybox =
                compute_exact_producer_box_extents(ctx.dag, node, cnode, inner_fp->pure_box);
            if (ybox.size() >= 2) {
                req_span_y = (std::max)(req_span_y, ybox[1]);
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
        fold_f = compute_sliding_fold_factor(
            req_span_y + 1, node.root_bounds[1].extent_est, ctx.tuning.tactics.max_sliding_fold);
    }
    uint64_t eff_ring_bytes = pbox_bytes;
    if (fold_f > 0 && pbox.size() >= 2 && pbox[1] > fold_f) {
        eff_ring_bytes = (pbox_bytes * static_cast<uint64_t>(fold_f) +
                          static_cast<uint64_t>(pbox[1]) - 1) /
                         static_cast<uint64_t>(pbox[1]);
    } else if (fold_f == 0 && num_func_stages(node) >= 2 &&
               try_fuse_cpu_zero_halo_multistage(ctx, cand, idx, node, common_host, hnode, hspec,
                                                 read_sites, inner_var, eff_ring_bytes,
                                                 stack_budget, l2_budget, active_l2)) {
        return true;
    }
    if (active_l2[static_cast<size_t>(common_host)] + eff_ring_bytes > l2_budget ||
        !place_sliding_window(cand, ctx.dag, idx, hnode.name, outer_var, inner_var,
                              fold_f > 0 ? node.root_bounds[1].var : std::string{}, fold_f)) {
        return false;
    }
    std::vector<int64_t> slide_box = pbox;
    if (slide_box.size() >= 2) {
        slide_box[1] = 1;
    }
    retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                    FusionDepth::SlidingRing, &slide_box);
    active_l2[static_cast<size_t>(common_host)] += eff_ring_bytes;
    return true;
}

bool try_fuse_cpu_per_row_fallback(const TacticContext &ctx,
                                   ScheduleTree &cand,
                                   int idx,
                                   const FuncNode &node,
                                   int common_host,
                                   const FuncNode &hnode,
                                   const FuncScheduleSpec &hspec,
                                   const std::vector<std::pair<int, int>> &read_sites,
                                   const std::string &inner_var,
                                   uint64_t pbox_bytes,
                                   uint64_t stack_budget,
                                   uint64_t l2_budget,
                                   std::vector<std::vector<int64_t>> &box_of,
                                   std::vector<uint64_t> &active_l2) {
    if (read_sites.size() != 1 || any_outgoing_edge_has_gather(ctx.dag, node) ||
        max_outgoing_stencil_span(ctx.dag, node, 1) > 1 ||
        any_stage(node, [](const StageAnalysis &sa) {
            return sa.has_scatter_store || sa.has_sequential_self_dep;
        })) {
        return false;
    }
    const int sole_cidx = read_sites[0].first;
    const FuncNode *target_anc = &hnode;
    const FuncScheduleSpec *target_spec = &hspec;
    std::string target_var = inner_var;
    if (sole_cidx >= 0 && sole_cidx != common_host &&
        static_cast<size_t>(sole_cidx) < ctx.dag.nodes.size()) {
        const FuncNode &cn = ctx.dag.nodes[static_cast<size_t>(sole_cidx)];
        const FuncScheduleSpec &cs = cand.funcs[static_cast<size_t>(sole_cidx)];
        if ((cs.placement == PlacementKind::ComputeAt ||
             cs.placement == PlacementKind::StoreAtComputeAt) &&
            !cs.stages.empty() && cn.root_bounds.size() >= 2) {
            const std::string &cy_var = cn.root_bounds[1].var;
            const SimulatedStage csim = simulate_stage_loops(cn, ctx.trace, cs.stages[0]);
            const bool has_cy = csim.valid && std::any_of(
                csim.inner_to_outer.begin(), csim.inner_to_outer.end(), [&](const SimulatedLoop &sl) {
                    return !sl.is_rvar && sl.var == cy_var && sl.annotation == LoopAnnotation::Serial;
                });
            if (has_cy) {
                target_anc = &cn;
                target_spec = &cs;
                target_var = cy_var;
            }
        }
    }
    if (target_var.empty()) {
        return false;
    }
    const auto rfp = compute_loop_footprint(*target_anc, ctx.trace, target_spec->stages[0], target_var);
    if (!rfp.has_value()) {
        return false;
    }
    std::vector<int64_t> anc_box = rfp->pure_box;
    if (target_anc != &hnode && !box_of[static_cast<size_t>(target_anc->topo_index)].empty()) {
        const auto &cb = box_of[static_cast<size_t>(target_anc->topo_index)];
        for (size_t d = 0; d < anc_box.size() && d < cb.size(); ++d) {
            anc_box[d] = (std::min)(anc_box[d], cb[d]);
        }
    }
    const std::vector<int64_t> rbox =
        compute_exact_producer_box_extents(ctx.dag, node, *target_anc, anc_box);
    const uint64_t rbytes = compute_box_bytes(node, rbox);
    if ((rbox.size() >= 2 && rbox[1] > 1) || rbytes == 0 || rbytes >= pbox_bytes ||
        active_l2[static_cast<size_t>(common_host)] + rbytes > l2_budget) {
        return false;
    }
    const MemoryType rmem = (rbytes <= stack_budget) ? MemoryType::Stack : MemoryType::Auto;
    if (!place_compute_at(cand, ctx.dag, idx, target_anc->name, target_var,
                          rmem, /*hoist_storage=*/false)) {
        return false;
    }
    retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                    FusionDepth::OuterTileComputeAt, &rbox);
    box_of[static_cast<size_t>(idx)] = rbox;
    active_l2[static_cast<size_t>(common_host)] += rbytes;
    return true;
}

bool try_fuse_cpu_producer_in_lattice(const TacticContext &ctx,
                                      ScheduleTree &cand,
                                      int idx,
                                      const FuncNode &node,
                                      int common_host,
                                      const FuncNode &hnode,
                                      const FuncScheduleSpec &hspec,
                                      const std::vector<std::pair<int, int>> &read_sites,
                                      const std::string &outer_var,
                                      const std::string &inner_var,
                                      const std::vector<int64_t> &pbox,
                                      uint64_t pbox_bytes,
                                      FusionDepth target_level,
                                      uint64_t stack_budget,
                                      uint64_t l2_budget,
                                      std::vector<std::vector<int64_t>> &box_of,
                                      std::vector<uint64_t> &active_l2) {
    const bool want_slide =
        (target_level == FusionDepth::SlidingRing) &&
        !inner_var.empty() && node.root_bounds.size() >= 2 &&
        !any_stage(node, [](const StageAnalysis &sa) {
            return sa.has_scatter_store || sa.has_sequential_self_dep;
        });
    if (want_slide &&
        try_fuse_cpu_sliding_ring(ctx, cand, idx, node, common_host, hnode, hspec, read_sites,
                                  outer_var, inner_var, pbox, pbox_bytes, stack_budget,
                                  l2_budget, active_l2)) {
        return true;
    }

    const MemoryType mem = (pbox_bytes <= stack_budget) ? MemoryType::Stack : MemoryType::Auto;
    if (active_l2[static_cast<size_t>(common_host)] + pbox_bytes <= l2_budget &&
        place_compute_at(cand, ctx.dag, idx, hnode.name, outer_var, mem, /*hoist_storage=*/false)) {
        retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                        FusionDepth::OuterTileComputeAt, &pbox);
        active_l2[static_cast<size_t>(common_host)] += pbox_bytes;
        return true;
    }
    return try_fuse_cpu_per_row_fallback(ctx, cand, idx, node, common_host, hnode, hspec,
                                         read_sites, inner_var, pbox_bytes, stack_budget,
                                         l2_budget, box_of, active_l2);
}

bool materialize_high_fanout_cpu_hub(const TacticContext &ctx,
                                     ScheduleTree &cand,
                                     int idx,
                                     const FuncNode &node) {
    FuncScheduleSpec &spec = cand.funcs[static_cast<size_t>(idx)];
    if (spec.placement != PlacementKind::ComputeRoot) {
        place_root(cand, ctx.dag, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                   ctx.tuning.grammar, idx);
    }
    if (spec.has_lock(ScheduleLock::Stages) || node.root_bounds.size() < 2) {
        return false;
    }
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const int eff_threads = (std::max)(1, ctx.hw_model.raw_profile.core_topology.effective_threads());
    const int target_tasks = (std::max)(eff_threads * (std::max)(1, ttune.cpu_wave_tasks_per_thread), 8);
    const int64_t ext_y = (std::max<int64_t>)(1, node.root_bounds[1].extent_est);
    CPUCandidateConfig rcfg;
    rcfg.lattice_level = FusionDepth::AllRoot;
    rcfg.tile_y = static_cast<int>(std::clamp<int64_t>(
        (ext_y + target_tasks - 1) / target_tasks, 4, (std::max)(4, ttune.max_tile_y_factor / 4)));
    rcfg.fuse_outer_parallel = true;
    apply_stage_schedules(spec, node, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                          rcfg, GPUCandidateConfig{}, ctx.tuning.grammar);
    const int nat_v = natural_vector_lanes(node, ctx.hw_model.raw_profile);
    if (nat_v >= 2 && !node.root_bounds.empty()) {
        set_storage_layout(cand, idx, {}, node.root_bounds[0].var, nat_v);
    }
    return true;
}

int find_common_root_host(const FuncGraphInfo &dag,
                          const ScheduleTree &cand,
                          const std::vector<std::pair<int, int>> &read_sites) {
    const std::vector<int> sinks = root_host_indices(dag, cand);
    int common_host = -1;
    for (const auto &[c_idx, _] : read_sites) {
        if (c_idx < 0 || static_cast<size_t>(c_idx) >= sinks.size() ||
            sinks[static_cast<size_t>(c_idx)] < 0) {
            return -1;
        }
        const int h = sinks[static_cast<size_t>(c_idx)];
        if (common_host < 0) {
            common_host = h;
        } else if (common_host != h) {
            return -1;
        }
    }
    return common_host;
}

std::vector<int64_t> compute_union_producer_box(
    const FuncGraphInfo &dag,
    const FuncNode &node,
    const FuncNode &hnode,
    const std::vector<std::pair<int, int>> &read_sites,
    const std::vector<std::vector<int64_t>> &box_of,
    const std::vector<int64_t> &host_box) {
    std::vector<int64_t> pbox;
    for (const auto &[c_idx, _] : read_sites) {
        if (c_idx < 0 || static_cast<size_t>(c_idx) >= dag.nodes.size()) {
            continue;
        }
        const FuncNode &cnode = dag.nodes[static_cast<size_t>(c_idx)];
        const std::vector<int64_t> &cbox =
            !box_of[static_cast<size_t>(c_idx)].empty() ? box_of[static_cast<size_t>(c_idx)] : host_box;
        const std::vector<int64_t> req = compute_exact_producer_box_extents(dag, node, cnode, cbox);
        if (pbox.empty()) {
            pbox = req;
        } else {
            for (size_t d = 0; d < pbox.size() && d < req.size(); ++d) {
                pbox[d] = (std::max)(pbox[d], req[d]);
            }
        }
    }
    if (pbox.empty()) {
        pbox = compute_exact_producer_box_extents(dag, node, hnode, host_box);
    }
    return pbox;
}

bool should_inline_between_hubs(const FuncGraphInfo &dag,
                                const FuncNode &node,
                                const GrammarConfig &gtune) {
    const bool has_inc_gather = std::any_of(
        node.incoming_edges.begin(), node.incoming_edges.end(),
        [](const EdgeFootprint &ef) { return ef.has_data_dependent_gather; });
    return can_inline_func(node) && num_func_stages(node) == 1 && node.consumers.size() == 1 &&
           !any_outgoing_edge_has_gather(dag, node) && !has_inc_gather &&
           total_node_alu_ops(node) <= gtune.max_inlined_ast_ops &&
           max_outgoing_stencil_span(dag, node, 0) <= 1 &&
           max_outgoing_stencil_span(dag, node, 1) <= 1;
}

bool sweep_subgraph_lattice(const TacticContext &ctx,
                            const Subgraph &sg,
                            FusionDepth target_level,
                            bool allow_inline,
                            ScheduleTree &cand,
                            bool keep_high_fanout_root = false,
                            bool preserve_gpu_hubs = false) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    const uint64_t l2_budget = tier_budget_bytes(ctx, MemoryTierId::L2);
    const uint64_t l1_budget = tier_budget_bytes(ctx, MemoryTierId::L1D);

    const std::set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    const std::set<int> cut_set(sg.root_cut_func_indices.begin(), sg.root_cut_func_indices.end());
    std::vector<int> order = sg.func_indices;
    std::sort(order.begin(), order.end(), std::greater<int>());

    SharedMemoryLivenessArena shared_arena;
    shared_arena.reset(ctx.dag.nodes.size(), shared_budget);
    std::vector<uint64_t> active_l2(ctx.dag.nodes.size(), 0);
    std::vector<std::vector<int64_t>> box_of(ctx.dag.nodes.size());
    const int sink_idx = sg.func_indices.back();
    bool changed = false;

    for (int idx : order) {
        if (idx < 0 || static_cast<size_t>(idx) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(idx)];
        FuncScheduleSpec &spec = cand.funcs[static_cast<size_t>(idx)];
        if (node.is_output || is_extern_func(node) || cut_set.count(idx) > 0 ||
            spec.has_lock(ScheduleLock::Placement)) {
            if (spec.placement == PlacementKind::ComputeRoot && !spec.stages.empty()) {
                std::string ov, iv;
                if (find_root_host_anchors(node, ctx.trace, cand, is_gpu, &ov, &iv)) {
                    if (const auto fp = compute_loop_footprint(node, ctx.trace, spec.stages[0], ov)) {
                        box_of[static_cast<size_t>(idx)] = fp->pure_box;
                    }
                }
            }
            continue;
        }

        const auto read_sites = collect_effective_read_sites(ctx.dag, cand, idx);
        if (read_sites.empty() || (!is_gpu && is_transpose_of_sequential_scan(ctx.dag, node))) {
            continue;
        }

        const bool only_direct_sink = (read_sites.size() == 1 && read_sites[0].first == sink_idx);
        const bool is_shared_hub =
            (static_cast<int>(node.consumers.size()) >= ttune.shared_hub_min_consumers ||
             (node.consumers.size() == 2 &&
              total_node_alu_ops(node) > ctx.tuning.grammar.max_inlined_ast_ops / 2));
        if (!is_gpu && keep_high_fanout_root && is_shared_hub && !only_direct_sink) {
            changed |= materialize_high_fanout_cpu_hub(ctx, cand, idx, node);
            continue;
        }

        const bool fuse_sink_tail_hub =
            (!is_gpu && keep_high_fanout_root && is_shared_hub && only_direct_sink);
        if ((!fuse_sink_tail_hub &&
             should_inline_in_lattice(ctx.dag, cand, node, read_sites, sg_set, ctx.hw_model,
                                      ctx.tuning, allow_inline, preserve_gpu_hubs)) ||
            (!is_gpu && keep_high_fanout_root && allow_inline &&
             should_inline_between_hubs(ctx.dag, node, ctx.tuning.grammar))) {
            if (spec.placement != PlacementKind::ComputeInline && place_inline(cand, ctx.dag, idx)) {
                changed = true;
            }
            continue;
        }

        const int common_host = find_common_root_host(ctx.dag, cand, read_sites);
        if (common_host < 0 || common_host == idx || !nothing_anchored_to(cand, node.name)) {
            continue;
        }
        const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(common_host)];
        const FuncScheduleSpec &hspec = cand.funcs[static_cast<size_t>(common_host)];
        std::string outer_var, inner_var;
        if (hspec.stages.empty() ||
            !find_root_host_anchors(hnode, ctx.trace, cand, is_gpu, &outer_var, &inner_var)) {
            continue;
        }
        const auto outer_fp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], outer_var);
        if (!outer_fp.has_value()) {
            continue;
        }
        if (box_of[static_cast<size_t>(common_host)].empty()) {
            box_of[static_cast<size_t>(common_host)] = outer_fp->pure_box;
        }
        const std::vector<int64_t> pbox =
            compute_union_producer_box(ctx.dag, node, hnode, read_sites, box_of, outer_fp->pure_box);
        box_of[static_cast<size_t>(idx)] = pbox;
        const uint64_t pbox_bytes = compute_box_bytes(node, pbox);
        const uint64_t root_bytes = static_cast<uint64_t>((std::max<int64_t>)(1, node.estimated_root_bytes));
        if (pbox_bytes >= root_bytes && root_bytes > l1_budget) {
            continue;
        }

        if (is_gpu) {
            changed |= try_fuse_gpu_producer_in_lattice(
                ctx, cand, idx, node, common_host, hnode, hspec, read_sites,
                outer_var, inner_var, pbox, shared_arena);
        } else {
            changed |= try_fuse_cpu_producer_in_lattice(
                ctx, cand, idx, node, common_host, hnode, hspec, read_sites,
                outer_var, inner_var, pbox, pbox_bytes, target_level,
                stack_budget, l2_budget, box_of, active_l2);
        }
    }

    bool all_non_root_placed = true;
    for (int idx : order) {
        if (idx < 0 || static_cast<size_t>(idx) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(idx)];
        const FuncScheduleSpec &spec = cand.funcs[static_cast<size_t>(idx)];
        if (node.is_output || is_extern_func(node) || cut_set.count(idx) > 0 ||
            spec.has_lock(ScheduleLock::Placement)) {
            continue;
        }
        if (spec.placement == PlacementKind::ComputeRoot) {
            all_non_root_placed = false;
            break;
        }
    }
    if (is_gpu && !allow_inline && !all_non_root_placed) {
        return false;
    }
    if (!is_gpu && keep_high_fanout_root) {
        try_apply_sibling_compute_with(cand, ctx.dag, ctx.trace, sg);
    }
    return changed;
}

bool has_outer_x_tile_split(const FuncNode &node, const FuncScheduleSpec *spec) {
    if (spec == nullptr || spec->stages.empty() || node.root_bounds.empty()) {
        return false;
    }
    const std::string &x_var = node.root_bounds[0].var;
    int x_splits = 0;
    for (const SplitDirective &sp : spec->stages[0].splits) {
        if (sp.old_var == x_var || sp.old_var.find("pg_xtile") == 0) {
            ++x_splits;
        }
    }
    return x_splits >= 2;
}

struct StencilChainInfo {
    std::vector<int> chain;
    int inline_tail_idx = -1;
    int boundary_wrap_idx = -1;
};

int find_2d_stencil_predecessor(const FuncGraphInfo &dag,
                                const FuncNode &cn,
                                const std::set<int> &sg_set) {
    for (const EdgeFootprint &ef : cn.incoming_edges) {
        const FuncNode *pn = dag.find_node(ef.producer_name);
        if (!pn || sg_set.count(pn->topo_index) == 0 || is_extern_func(*pn) ||
            pn->consumers.size() != 1 || pn->stages.size() != 1 || !pn->stages[0].is_pure ||
            pn->root_bounds.size() != 2 || ef.has_data_dependent_gather ||
            ef.is_downsample || ef.is_upsample) {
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
    const std::set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    int cur = sg.func_indices.back();
    std::vector<int> rev_chain;
    std::set<int> seen_chain;

    if (cur >= 0 && static_cast<size_t>(cur) < dag.nodes.size()) {
        const FuncNode &sn = dag.nodes[static_cast<size_t>(cur)];
        if (!is_extern_func(sn) && sn.stages.size() == 1 && sn.stages[0].is_pure &&
            sn.root_bounds.size() == 2 && sn.incoming_edges.size() == 1) {
            const EdgeFootprint &ef0 = sn.incoming_edges[0];
            const FuncNode *pn0 = dag.find_node(ef0.producer_name);
            const int64_t sx0 = !ef0.stencil_span_per_dim.empty() ? ef0.stencil_span_per_dim[0] : 1;
            const int64_t sy0 = ef0.stencil_span_per_dim.size() >= 2 ? ef0.stencil_span_per_dim[1] : 1;
            if (pn0 && sg_set.count(pn0->topo_index) > 0 && !is_extern_func(*pn0) &&
                pn0->consumers.size() == 1 && pn0->stages.size() == 1 && pn0->stages[0].is_pure &&
                pn0->root_bounds.size() == 2 && sx0 <= 1 && sy0 <= 1 &&
                !ef0.has_data_dependent_gather && !ef0.is_downsample && !ef0.is_upsample) {
                rev_chain.push_back(cur);
                seen_chain.insert(cur);
                info.inline_tail_idx = pn0->topo_index;
                cur = find_2d_stencil_predecessor(dag, *pn0, sg_set);
            }
        }
    }
    while (cur >= 0 && static_cast<size_t>(cur) < dag.nodes.size() &&
           sg_set.count(cur) > 0 && seen_chain.insert(cur).second) {
        const FuncNode &cn = dag.nodes[static_cast<size_t>(cur)];
        if (is_extern_func(cn) || cn.stages.size() != 1 || !cn.stages[0].is_pure ||
            cn.root_bounds.size() != 2 || cn.root_bounds[0].extent_est < 128 ||
            cn.root_bounds[1].extent_est < 128) {
            break;
        }
        rev_chain.push_back(cur);
        cur = find_2d_stencil_predecessor(dag, cn, sg_set);
    }
    if (rev_chain.size() < 8) {
        return info;
    }
    info.chain.assign(rev_chain.rbegin(), rev_chain.rend());
    const FuncNode &head0 = dag.nodes[static_cast<size_t>(info.chain.front())];
    for (const std::string &pname : head0.producers) {
        const FuncNode *pn = dag.find_node(pname);
        if (pn && sg_set.count(pn->topo_index) > 0 && pn->consumers.size() == 1 &&
            can_inline_func(*pn) && pn->stages.size() == 1 &&
            (pn->has_boundary_clamp_select ||
             is_pure_input_boundary_wrapper(dag, *pn, total_node_alu_ops(*pn), 64))) {
            info.boundary_wrap_idx = pn->topo_index;
            break;
        }
    }
    return info;
}

bool schedule_stencil_chain_chunk(const TacticContext &ctx,
                                  const std::vector<int> &chain,
                                  int head_pos,
                                  int chunk_size,
                                  int gx,
                                  int gy,
                                  uint64_t l2_budget,
                                  ScheduleTree &cand,
                                  std::set<std::string> &mutated) {
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int head_idx = chain[static_cast<size_t>(head_pos)];
    const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(head_idx)];
    FuncScheduleSpec *hspec = cand.find_func(hnode.name);
    if (!hspec || hspec->has_lock(ScheduleLock::Placement) ||
        hspec->has_lock(ScheduleLock::Stages)) {
        return false;
    }
    clear_placement_anchors(*hspec);
    const int vec = (std::max)(4, natural_vector_lanes(hnode, hw));
    const int raw_tx = static_cast<int>((hnode.root_bounds[0].extent_est + gx - 1) / gx);
    const int tx = (std::max)(vec * 2, ((raw_tx + vec - 1) / vec) * vec);
    const int ty = (std::max)(64, static_cast<int>((hnode.root_bounds[1].extent_est + gy - 1) / gy));

    StageScheduleSpec hst;
    hst.stage_index = 0;
    hst.splits.push_back({hnode.root_bounds[0].var, "pg_ch_xo", "pg_ch_xt", tx, TailStrategy::ShiftInwards, false});
    hst.splits.push_back({"pg_ch_xt", "pg_ch_xti", "pg_ch_xi", vec,
                          hnode.round_up_safe ? TailStrategy::RoundUp : TailStrategy::ShiftInwards, false});
    hst.splits.push_back({hnode.root_bounds[1].var, "pg_ch_yo", "pg_ch_yi", ty, TailStrategy::ShiftInwards, false});
    hst.fuses.push_back({"pg_ch_xo", "pg_ch_yo", "pg_ch_par"});
    hst.reorder_vars = {"pg_ch_xi", "pg_ch_xti", "pg_ch_yi", "pg_ch_par"};
    hst.bindings = {{"pg_ch_xi", LoopAnnotation::Vectorize, false},
                    {"pg_ch_par", LoopAnnotation::Parallel, false}};
    if (!set_stage_loops(cand, ctx.dag, head_idx, std::move(hst))) {
        return false;
    }
    set_never_partition(cand, head_idx, true);
    if (FuncScheduleSpec *hfs = cand.find_func(hnode.name)) {
        hfs->tile_x = tx;
        hfs->tile_y = ty;
    }
    mutated.insert(hnode.name);

    const int lo = (std::max)(0, head_pos - chunk_size + 1);
    uint64_t chunk_l2_bytes = 0;
    for (int i = head_pos - 1; i >= lo; --i) {
        const int p_idx = chain[static_cast<size_t>(i)];
        const FuncNode &pnode = ctx.dag.nodes[static_cast<size_t>(p_idx)];
        const int64_t span_y = (std::max<int64_t>)(2, max_outgoing_stencil_span(ctx.dag, pnode, 1));
        int fold_f = 2;
        while (fold_f < span_y + 1 && fold_f < ctx.tuning.tactics.max_sliding_fold) {
            fold_f *= 2;
        }
        const uint64_t est_ring =
            static_cast<uint64_t>(tx + static_cast<int>(span_y) * (head_pos - i)) *
            static_cast<uint64_t>(fold_f) *
            static_cast<uint64_t>((std::max)(1, pnode.bytes_per_point));
        if (chunk_l2_bytes + est_ring > l2_budget * 2 ||
            !place_sliding_window(cand, ctx.dag, p_idx, hnode.name, "pg_ch_par", "pg_ch_yi",
                                  std::string{}, /*fold_factor=*/0)) {
            return false;
        }
        const int p_vec = (std::max)(4, natural_vector_lanes(pnode, hw));
        StageScheduleSpec pst;
        pst.stage_index = 0;
        pst.splits.push_back({pnode.root_bounds[0].var, "pg_chp_xo", "pg_chp_xi", p_vec,
                              TailStrategy::ShiftInwards, false});
        pst.reorder_vars = {"pg_chp_xi", "pg_chp_xo", pnode.root_bounds[1].var};
        pst.bindings.push_back({"pg_chp_xi", LoopAnnotation::Vectorize, false});
        if (!set_stage_loops(cand, ctx.dag, p_idx, std::move(pst))) {
            return false;
        }
        set_never_partition(cand, p_idx, true);
        chunk_l2_bytes += est_ring;
        mutated.insert(pnode.name);
    }
    return true;
}

void propose_chunked_stencil_chain(const TacticContext &ctx,
                                   const ScheduleTree &base_tree,
                                   const Subgraph &sg,
                                   std::vector<Proposal> &out) {
    if (ctx.hw_model.caps.is_gpu || sg.func_indices.size() < 8) {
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
    const FuncNode &sink_node = ctx.dag.nodes[static_cast<size_t>(info.chain.back())];
    const int64_t sink_w = sink_node.root_bounds[0].extent_est;
    const int64_t sink_h = sink_node.root_bounds[1].extent_est;
    const int64_t min_tile_x = static_cast<int64_t>((std::max)(4, natural_vector_lanes(sink_node, hw))) * 8;
    std::vector<std::pair<int, int>> grid_shapes = {
        choose_balanced_tile_grid(p_cores, sink_w, sink_h, min_tile_x)};
    const auto double_grid = choose_balanced_tile_grid(p_cores * 2, sink_w, sink_h, min_tile_x);
    if (double_grid != grid_shapes.front()) {
        grid_shapes.push_back(double_grid);
    }
    const uint64_t l2_budget = tier_budget_bytes(ctx, MemoryTierId::L2);
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (const auto &[gx, gy] : grid_shapes) {
        for (int chunk_size : {11, 8, 6}) {
            if (chunk_size >= static_cast<int>(info.chain.size())) {
                continue;
            }
            ScheduleTree cand = base_tree;
            std::set<std::string> mutated;
            if (info.inline_tail_idx >= 0 && place_inline(cand, ctx.dag, info.inline_tail_idx)) {
                mutated.insert(ctx.dag.nodes[static_cast<size_t>(info.inline_tail_idx)].name);
            }
            if (info.boundary_wrap_idx >= 0 && place_inline(cand, ctx.dag, info.boundary_wrap_idx)) {
                mutated.insert(ctx.dag.nodes[static_cast<size_t>(info.boundary_wrap_idx)].name);
            }
            bool valid_plan = true;
            for (int j = static_cast<int>(info.chain.size()) - 1; j >= 0 && valid_plan; j -= chunk_size) {
                valid_plan = schedule_stencil_chain_chunk(
                    ctx, info.chain, j, chunk_size, gx, gy, l2_budget, cand, mutated);
            }
            if (valid_plan && !mutated.empty() && cand.structural_hash() != base_tree.structural_hash()) {
                add_synthesized_proposal(
                    out, "FuseSubgraph:ChunkedChain", sink_node.name, std::move(cand), sg.id,
                    std::move(mutated), prio,
                    "partitioned " + std::to_string(info.chain.size()) +
                        "-stage 2D stencil chain into " + std::to_string(chunk_size) +
                        "-stage L2 sliding-window chunks over " + std::to_string(gx) + "x" +
                        std::to_string(gy) + " coarse parallel tiles",
                    ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
            }
        }
    }
}

void propose_cascaded_chain(const TacticContext &ctx,
                            const ScheduleTree &base_tree,
                            const Subgraph &sg,
                            const std::string &sink_name,
                            double prio,
                            std::vector<Proposal> &out) {
    if (sg.func_indices.size() < 3) {
        return;
    }
    ScheduleTree chain_cand = base_tree;
    if (!sweep_subgraph_lattice(ctx, sg, FusionDepth::SlidingRing, /*allow_inline=*/true, chain_cand)) {
        return;
    }
    const uint64_t l1_half = tier_budget_bytes(ctx, MemoryTierId::L1D) / 2;
    const uint64_t stack_cap = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    const uint64_t cascade_cap = (std::min)(l1_half, stack_cap);
    std::set<std::string> cascaded;
    for (int fi : sg.func_indices) {
        if (fi < 0 || static_cast<size_t>(fi) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &pnode = ctx.dag.nodes[static_cast<size_t>(fi)];
        FuncScheduleSpec &ps = chain_cand.funcs[static_cast<size_t>(fi)];
        if (pnode.is_output || is_extern_func(pnode) ||
            (ps.placement != PlacementKind::ComputeAt &&
             ps.placement != PlacementKind::StoreAtComputeAt) ||
            ps.has_lock(ScheduleLock::Placement) || !ps.stagings.empty() ||
            !nothing_anchored_to(chain_cand, pnode.name) ||
            any_outgoing_edge_has_gather(ctx.dag, pnode)) {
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
        const FuncNode &mnode = ctx.dag.nodes[static_cast<size_t>(m_idx)];
        const FuncScheduleSpec &ms = chain_cand.funcs[static_cast<size_t>(m_idx)];
        if (mnode.stages.size() != 1 || !ms.stagings.empty() ||
            (ms.placement != PlacementKind::ComputeAt &&
             ms.placement != PlacementKind::StoreAtComputeAt) ||
            ms.stages.empty() || ms.compute_at_func == pnode.name) {
            continue;
        }
        const SimulatedStage msim = simulate_stage_loops(mnode, ctx.trace, ms.stages[0]);
        std::string m_inner;
        if (msim.valid) {
            for (const SimulatedLoop &sl : msim.inner_to_outer) {
                if (!sl.is_rvar && sl.annotation == LoopAnnotation::Serial) {
                    m_inner = sl.var;
                    break;
                }
            }
        }
        if (m_inner.empty()) {
            continue;
        }
        const auto mfp = compute_loop_footprint(mnode, ctx.trace, ms.stages[0], m_inner);
        if (!mfp.has_value()) {
            continue;
        }
        const std::vector<int64_t> pbox =
            compute_exact_producer_box_extents(ctx.dag, pnode, mnode, mfp->pure_box);
        const uint64_t pbytes = compute_box_bytes(pnode, pbox);
        if (pbytes > 0 && pbytes <= cascade_cap &&
            place_compute_at(chain_cand, ctx.dag, fi, mnode.name, m_inner,
                             MemoryType::Stack, /*hoist_storage=*/false)) {
            chain_cand.funcs[static_cast<size_t>(fi)].async_producer = false;
            retile_attached(chain_cand.funcs[static_cast<size_t>(fi)], pnode, ctx,
                            FusionDepth::InnerSubtileComputeAt);
            cascaded.insert(pnode.name);
            cascaded.insert(mnode.name);
        }
    }
    if (!cascaded.empty() && chain_cand.structural_hash() != base_tree.structural_hash()) {
        add_synthesized_proposal(
            out, "FuseSubgraph:CascadedChain", sink_name,
            std::move(chain_cand), sg.id, std::move(cascaded), prio,
            "cascaded single-consumer producers into intermediate inner loops in L1/Stack",
            ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
    }
}

void propose_coscheduled_sibling_staging(const TacticContext &ctx,
                                         const ScheduleTree &fused_tree,
                                         const Subgraph &sg,
                                         std::vector<Proposal> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    const uint64_t cap = is_gpu ? shared_budget : stack_budget;

    std::map<std::string, std::vector<std::string>> sibling_groups;
    for (const FuncScheduleSpec &fs : fused_tree.funcs) {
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
        const FuncNode *hnode = ctx.dag.find_node(host_name);
        const FuncScheduleSpec *hspec = hnode ? fused_tree.find_func(host_name) : nullptr;
        if (!hnode || !hspec || hspec->placement != PlacementKind::ComputeRoot ||
            hspec->stages.empty()) {
            continue;
        }
        std::string outer_anchor;
        std::string inner_anchor;
        if (!find_root_host_anchors(*hnode, ctx.trace, fused_tree, is_gpu,
                                    &outer_anchor, &inner_anchor)) {
            continue;
        }
        const std::string at_var = (!is_gpu && !inner_anchor.empty()) ? inner_anchor : outer_anchor;
        if (at_var.empty()) {
            continue;
        }
        const auto lfp = compute_loop_footprint(*hnode, ctx.trace, hspec->stages[0], at_var);
        if (!lfp.has_value()) {
            continue;
        }
        const std::set<std::string> member_set(members.begin(), members.end());
        ScheduleTree staged = fused_tree;
        std::set<std::string> mutated(members.begin(), members.end());
        int wrapped = 0;
        for (const FuncNode &pnode : ctx.dag.nodes) {
            if (wrapped >= 2) {
                break;
            }
            if (pnode.is_output || is_extern_func(pnode) || member_set.count(pnode.name) > 0) {
                continue;
            }
            const FuncScheduleSpec *pspec = staged.find_func(pnode.name);
            if (!pspec || pspec->placement != PlacementKind::ComputeRoot ||
                pspec->has_lock(ScheduleLock::Placement) ||
                has_staging(*pspec, StagingKind::WrapEdge) ||
                has_staging(*pspec, StagingKind::SplitCone)) {
                continue;
            }
            std::vector<std::string> shared_consumers;
            for (const std::string &cn : pnode.consumers) {
                if (member_set.count(cn) > 0) {
                    shared_consumers.push_back(cn);
                }
            }
            if (shared_consumers.size() < 2) {
                continue;
            }
            const std::vector<int64_t> pbox =
                compute_exact_producer_box_extents(ctx.dag, pnode, *hnode, lfp->pure_box);
            const uint64_t pbytes = compute_box_bytes(pnode, pbox);
            if (pbytes == 0 || pbytes > cap) {
                continue;
            }
            StagingSpec wrap = build_edge_staging_spec(
                ctx, pnode, pspec->placement, *hnode, *hspec, std::move(shared_consumers), at_var,
                pbox, pbytes, is_gpu ? MemoryType::GPUShared : MemoryType::Stack);
            if (add_wrapper_in(staged, ctx.dag, pnode.topo_index, std::move(wrap))) {
                mutated.insert(pnode.name);
                ++wrapped;
            }
        }
        if (wrapped > 0 && staged.structural_hash() != fused_tree.structural_hash()) {
            add_synthesized_proposal(
                out, "FuseSubgraph:CoScheduledSiblingStaging", host_name, std::move(staged),
                sg.id, std::move(mutated), ctx.tuning.tactics.sibling_fusion_priority,
                "co-staged shared operand tile in " +
                    (is_gpu ? std::string("GPUShared") : std::string("Stack")) +
                    " across compute_with sibling group anchored at " + host_name + "." + at_var,
                ScheduleLock::Placement | ScheduleLock::Storage);
        }
    }
}

void propose_sibling_fusion(const TacticContext &ctx,
                            const ScheduleTree &base_tree,
                            std::vector<Proposal> &out) {
    for (const Subgraph &sg : ctx.dag.subgraphs) {
        if (ctx.target_subgraph_id >= 0 && sg.id != ctx.target_subgraph_id) {
            continue;
        }
        ScheduleTree cand = base_tree;
        try_apply_sibling_compute_with(cand, ctx.dag, ctx.trace, sg);
        if (cand.structural_hash() == base_tree.structural_hash()) {
            continue;
        }
        std::set<std::string> mutated;
        std::string first_fn;
        for (size_t i = 0; i < cand.funcs.size(); ++i) {
            if (cand.funcs[i].compute_with_func != base_tree.funcs[i].compute_with_func) {
                mutated.insert(cand.funcs[i].func_name);
                if (first_fn.empty()) {
                    first_fn = cand.funcs[i].func_name;
                }
            }
        }
        if (!mutated.empty()) {
            add_synthesized_proposal(
                out, "FuseSubgraph:FuseSiblings", first_fn, cand, sg.id, std::move(mutated),
                ctx.tuning.tactics.sibling_fusion_priority,
                "fused sibling producer loops via compute_with to share input reads in one pass",
                ScheduleLock::Placement);
            propose_coscheduled_sibling_staging(ctx, cand, sg, out);
        }
    }
}

}  // namespace

void make_fuse_subgraph_proposals(const TacticContext &ctx,
                                  const ScheduleTree &base_tree,
                                  std::vector<Proposal> &out) {
    const bool want_vertical =
        ctx.wants_seed() &&
        ((ctx.active_triggers & (TacticTrigger::Seed | TacticTrigger::GroupMerge)) != 0u ||
         (ctx.active_triggers & TacticTrigger::PhaseMask) == 0u);
    const bool want_siblings =
        (ctx.active_triggers & (TacticTrigger::Seed | TacticTrigger::LaunchBound |
                                TacticTrigger::MemoryBound | TacticTrigger::CegarPhase)) != 0u;
    if (want_siblings && !want_vertical) {
        propose_sibling_fusion(ctx, base_tree, out);
        return;
    }
    if (!want_vertical) {
        return;
    }
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (const Subgraph &sg : ctx.dag.subgraphs) {
        if ((ctx.target_subgraph_id >= 0 && sg.id != ctx.target_subgraph_id) ||
            sg.func_indices.size() < 2) {
            continue;
        }
        const std::string &sink_name = ctx.dag.nodes[static_cast<size_t>(sg.func_indices.back())].name;
        auto try_variant = [&](FusionDepth lvl, bool allow_inl, const std::string &desc,
                               bool keep_high_fanout = false, bool preserve_gpu_hubs = false) {
            ScheduleTree cand = base_tree;
            if (sweep_subgraph_lattice(ctx, sg, lvl, allow_inl, cand, keep_high_fanout, preserve_gpu_hubs) &&
                cand.structural_hash() != base_tree.structural_hash()) {
                std::set<std::string> mutated;
                for (int fi : sg.func_indices) {
                    if (fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size()) {
                        mutated.insert(ctx.dag.nodes[static_cast<size_t>(fi)].name);
                    }
                }
                const std::string tactic_label =
                    keep_high_fanout  ? (std::string("FuseSubgraph") + ":SharedCut") :
                    preserve_gpu_hubs ? (std::string("FuseSubgraph") + ":SharedHubs") :
                                        std::string("FuseSubgraph");
                add_synthesized_proposal(
                    out, tactic_label, sink_name, std::move(cand), sg.id,
                    std::move(mutated), prio, desc,
                    ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
            }
        };

        if (is_gpu) {
            bool has_gpu_hubs = false;
            for (int fi : sg.func_indices) {
                if (fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size() &&
                    ctx.dag.nodes[static_cast<size_t>(fi)].consumers.size() >= 2) {
                    has_gpu_hubs = true;
                    break;
                }
            }
            if (!has_gpu_hubs ||
                static_cast<int>(sg.func_indices.size()) <=
                    ctx.tuning.tactics.non_inlined_lattice_max_nodes) {
                try_variant(FusionDepth::OuterTileComputeAt, /*allow_inl=*/false,
                            "fused subgraph producers into liveness-packed GPUShared tiles without stencil inlining");
            }
            try_variant(FusionDepth::OuterTileComputeAt, /*allow_inl=*/true,
                        "fused subgraph producers into liveness-packed GPUShared tiles and inlined pointwise helpers");
            if (has_gpu_hubs) {
                try_variant(FusionDepth::OuterTileComputeAt, /*allow_inl=*/true,
                            "fused multi-consumer GPU stencil hubs into GPUShared/Register while inlining single-consumer helpers",
                            /*keep_high_fanout=*/false, /*preserve_gpu_hubs=*/true);
            }
        } else {
            try_variant(FusionDepth::SlidingRing, /*allow_inl=*/true,
                        "fused subgraph producers into L1/L2 sliding-window rings and inlined cheap helpers");
            try_variant(FusionDepth::OuterTileComputeAt, /*allow_inl=*/true,
                        "fused subgraph producers into per-tile L1/L2 buffers");
            propose_chunked_stencil_chain(ctx, base_tree, sg, out);
            bool has_high_fanout = false;
            for (int fi : sg.func_indices) {
                if (fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size() &&
                    static_cast<int>(ctx.dag.nodes[static_cast<size_t>(fi)].consumers.size()) >=
                        ctx.tuning.tactics.shared_hub_min_consumers) {
                    has_high_fanout = true;
                    break;
                }
            }
            const FuncNode &sink_node = ctx.dag.nodes[static_cast<size_t>(sg.func_indices.back())];
            const FuncScheduleSpec *sink_spec = base_tree.find_func(sink_name);
            if (has_high_fanout && !has_outer_x_tile_split(sink_node, sink_spec)) {
                try_variant(FusionDepth::OuterTileComputeAt, /*allow_inl=*/true,
                            "kept shared intermediates at root with sibling compute_with and fused tails",
                            /*keep_high_fanout=*/true);
            }
            if (static_cast<int>(sg.func_indices.size()) <=
                ctx.tuning.tactics.non_inlined_lattice_max_nodes) {
                try_variant(FusionDepth::SlidingRing, /*allow_inl=*/false,
                            "materialized stencil intermediates as folded sliding rings without inlining");
                try_variant(FusionDepth::OuterTileComputeAt, /*allow_inl=*/false,
                            "staged boundary/stencil intermediates into per-tile L1/Stack buffers without inlining");
            }
            propose_cascaded_chain(ctx, base_tree, sg, sink_name, prio, out);
        }
    }
    if (want_siblings) {
        propose_sibling_fusion(ctx, base_tree, out);
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
