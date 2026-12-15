#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "synthesis/Tiling.h"
#include "util/Format.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Re-tiles `GPUShared` `ComputeAt` children anchored to a mutated GPU `ComputeRoot` host so
// their cooperative `(bx, by)` thread counts stay matched to the host's updated block shape.
void resync_gpu_shared_children(ScheduleTree &tree,
                                const FuncNode &host_node,
                                const TacticalContext &ctx) {
    if (!ctx.hw_model.caps.is_gpu) {
        return;
    }
    const FuncScheduleSpec *hspec = tree.find_func(host_node.name);
    if (!hspec || hspec->placement != PlacementKind::ComputeRoot || hspec->stages.empty()) {
        return;
    }
    std::string outer_var;
    if (!find_root_host_anchors(host_node, ctx.trace, tree, /*is_gpu=*/true, &outer_var, nullptr)) {
        return;
    }
    const auto hfp = compute_loop_footprint(host_node, ctx.trace, hspec->stages[0], outer_var);
    if (!hfp.has_value()) {
        return;
    }
    for (size_t fi = 0; fi < tree.funcs.size() && fi < ctx.dag.nodes.size(); ++fi) {
        FuncScheduleSpec &ps = tree.funcs[fi];
        if (ps.placement != PlacementKind::ComputeAt ||
            ps.memory_type != MemoryType::GPUShared ||
            ps.compute_at_func != host_node.name ||
            ps.has_lock(ScheduleLock::Stages)) {
            continue;
        }
        const FuncNode &pnode = ctx.dag.nodes[fi];
        const std::vector<int64_t> pbox =
            compute_exact_producer_box_extents(ctx.dag, pnode, host_node, hfp->pure_box);
        retile_attached_gpu_shared(ps, pnode, ctx, pbox, hspec);
    }
}

int min_downstream_split_factor(const StageScheduleSpec &st, const std::string &split_inner_var) {
    int min_f = 1;
    for (const SplitDirective &sp : st.splits) {
        if (sp.old_var == split_inner_var) {
            min_f = (std::max)(min_f, sp.factor);
        }
    }
    return min_f;
}

void classify_stage_loop_rvar(const FuncNode &node,
                              int stage_index,
                              const std::string &loop_var,
                              bool &is_rvar_out,
                              bool &is_sequential_rvar_out) {
    is_rvar_out = false;
    is_sequential_rvar_out = false;
    if (stage_index < 0 || stage_index >= static_cast<int>(node.stages.size())) {
        return;
    }
    const StageAnalysis &sa = node.stages[stage_index];
    for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
        const std::string &rname = sa.rvars[ri].var;
        if (loop_var == rname ||
            loop_var.rfind(rname + ".", 0) == 0 ||
            loop_var.rfind(rname + "_", 0) == 0) {
            is_rvar_out = true;
            if (sa.has_sequential_self_dep ||
                (ri < sa.rvar_is_associative.size() && !sa.rvar_is_associative[ri])) {
                is_sequential_rvar_out = true;
            }
        }
    }
}

// Applies a freshly synthesized `FuncScheduleSpec` stage list onto `cand` via Level-A
// `tile_and_order_stage` so `ScheduleLock` invariants are uniformly enforced.
bool apply_synthesized_stages_via_rewrite(ScheduleTree &cand,
                                          const FuncGraphInfo &dag,
                                          int func_idx,
                                          const FuncScheduleSpec &synthesized) {
    for (const StageScheduleSpec &st : synthesized.stages) {
        if (!tile_and_order_stage(cand, dag, func_idx, st)) {
            return false;
        }
    }
    if (FuncScheduleSpec *fs = cand.find_func(dag.nodes[static_cast<size_t>(func_idx)].name)) {
        fs->tile_x = synthesized.tile_x;
        fs->tile_y = synthesized.tile_y;
        fs->unroll_factor = synthesized.unroll_factor;
    }
    return true;
}

bool emit_synthesized_root_retile(const TacticalContext &ctx,
                                  const ScheduleTree &base_tree,
                                  const FuncNode &node,
                                  const FuncScheduleSpec &orig,
                                  const CPUCandidateConfig &ccfg,
                                  const GPUCandidateConfig &gcfg,
                                  const std::string &move_label,
                                  double prio,
                                  std::string rationale,
                                  std::vector<ScheduleMove> &out) {
    FuncScheduleSpec scratch = orig;
    apply_stage_schedules(scratch, node, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                          ccfg, gcfg, ctx.tuning.grammar);
    ScheduleTree cand = base_tree;
    if (apply_synthesized_stages_via_rewrite(cand, ctx.dag, node.topo_index, scratch) &&
        cand.structural_hash() != base_tree.structural_hash()) {
        emit_move(out, move_label, node.name, std::move(cand),
                  node.subgraph_id, {node.name}, prio, std::move(rationale),
                  ScheduleLock::Stages | ScheduleLock::SplitFactors);
        return true;
    }
    return false;
}

void propose_cache_block_tiling(const TacticalContext &ctx,
                                const ScheduleTree &base_tree,
                                std::vector<ScheduleMove> &out) {
    if (ctx.hw_model.caps.is_gpu) {
        return;
    }
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const uint64_t l1_budget = tier_budget_bytes(ctx, MemoryTierId::L1D);
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    int proposed_funcs = 0;
    for (const FuncNode &node : ctx.dag.nodes) {
        if (proposed_funcs >= 4) {
            break;
        }
        if (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) {
            continue;
        }
        if (is_extern_func(node) || node.root_bounds.size() < 2 || node.stages.empty()) {
            continue;
        }
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->placement != PlacementKind::ComputeRoot ||
            orig->has_lock(ScheduleLock::Stages) || orig->has_lock(ScheduleLock::SplitFactors) ||
            has_upstream_attached_producers(base_tree, node.name)) {
            continue;
        }
        const int64_t ext_x = node.root_bounds[0].extent_est;
        const int64_t ext_y = node.root_bounds[1].extent_est;
        if (ext_x < 64 || ext_y < 32) {
            continue;
        }

        const int nat_v = (std::max)(2, natural_vector_lanes(node, hw));
        const int bpp = (std::max)(1, node.bytes_per_point);
        const int active_bufs = (std::max)(2, static_cast<int>(node.producers.size()) + 1);
        const double tile_pts =
            static_cast<double>(l1_budget) / static_cast<double>(bpp * active_bufs);
        const int raw_side = (std::max)(nat_v * 2, static_cast<int>(std::sqrt(std::max(16.0, tile_pts))));
        const int tx_l1 = std::min<int>(
            static_cast<int>(ext_x / 2),
            ((raw_side + nat_v - 1) / nat_v) * nat_v);
        const int ty_l1 = std::clamp<int>(
            static_cast<int>(tile_pts / std::max(1, tx_l1)), 8,
            static_cast<int>(std::min<int64_t>(64, ext_y / 2)));

        const bool currently_2d = (orig->tile_x > nat_v * 2 && orig->tile_y > 1);
        CPUCandidateConfig ccfg;
        ccfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
        ccfg.fuse_outer_parallel = true;
        std::string rationale;
        if (!currently_2d && tx_l1 >= nat_v * 2 && ty_l1 >= 8) {
            ccfg.tile_x = tx_l1;
            ccfg.tile_y = ty_l1;
            rationale = "switched to " + std::to_string(tx_l1) + "x" + std::to_string(ty_l1) +
                        " 2D L1D-sized tile (" + format_bytes(static_cast<double>(l1_budget)) + " budget)";
        } else if (currently_2d) {
            ccfg.tile_x = 0;
            ccfg.tile_y = (std::max)(8, ty_l1);
            rationale = "switched to 1D " + std::to_string(ccfg.tile_y) +
                        "-row scanline strips for contiguous spatial streaming";
        } else {
            continue;
        }
        if (emit_synthesized_root_retile(ctx, base_tree, node, *orig, ccfg, GPUCandidateConfig{},
                                         "TuneLoops:CacheBlockTiling", prio, std::move(rationale), out)) {
            ++proposed_funcs;
        }
    }
}

void propose_gpu_thread_coarsening(const TacticalContext &ctx,
                                   const ScheduleTree &base_tree,
                                   std::vector<ScheduleMove> &out) {
    if (!ctx.hw_model.caps.is_gpu) {
        return;
    }
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int warp = (std::max)(16, ctx.hw_model.caps.warp_width);
    const int max_rdim = (std::max)(1, ctx.tuning.grammar.max_register_tile_dim);
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    int proposed_funcs = 0;
    for (const FuncNode &node : ctx.dag.nodes) {
        if (proposed_funcs >= 4) {
            break;
        }
        if (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) {
            continue;
        }
        if (is_extern_func(node) || node.root_bounds.size() < 2 || node.stages.empty()) {
            continue;
        }
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->placement != PlacementKind::ComputeRoot || orig->unroll_factor > 1 ||
            orig->has_lock(ScheduleLock::Stages) || orig->has_lock(ScheduleLock::SplitFactors) ||
            has_upstream_attached_producers(base_tree, node.name)) {
            continue;
        }
        const int64_t ext_x = node.root_bounds[0].extent_est;
        const int64_t ext_y = node.root_bounds[1].extent_est;
        if (ext_x < 64 || ext_y < 32) {
            continue;
        }
        const int reg_cap = max_live_ssa_unroll(
            node, 0, hw, /*is_gpu=*/true, ctx.tuning.grammar.register_accum_utilization_cap);
        const int cxy = (std::min)({4, max_rdim, reg_cap >= 4 ? 2 : 1});
        if (cxy < 2) {
            continue;
        }
        const int bx = (std::min)(warp, 32);
        const int by = (std::max)(1, (std::min)(8, ctx.hw_model.caps.max_gpu_workgroup_threads / bx));
        if (ext_x < static_cast<int64_t>(bx) * cxy || ext_y < static_cast<int64_t>(by) * cxy) {
            continue;
        }
        GPUCandidateConfig gcfg;
        gcfg.bx = bx;
        gcfg.by = by;
        gcfg.coarsen_x = cxy;
        gcfg.coarsen_y = cxy;
        gcfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
        if (emit_synthesized_root_retile(
                ctx, base_tree, node, *orig, CPUCandidateConfig{}, gcfg,
                "TuneLoops:GpuThreadCoarsening", prio,
                "applied " + std::to_string(cxy) + "x" + std::to_string(cxy) +
                    " per-thread coarsening over " + std::to_string(bx) + "x" +
                    std::to_string(by) + " blocks to amortize memory loads",
                out)) {
            ++proposed_funcs;
        }
    }
}

void propose_invert_broadcast(const TacticalContext &ctx,
                              const ScheduleTree &base_tree,
                              const FuncNode &rnode,
                              std::vector<ScheduleMove> &out) {
    if (is_extern_func(rnode) || rnode.root_bounds.size() < 4 || rnode.stages.size() != 1 ||
        !rnode.stages[0].is_pure) {
        return;
    }
    const FuncScheduleSpec *rs = base_tree.find_func(rnode.name);
    if (!rs || rs->placement != PlacementKind::ComputeRoot ||
        rs->has_lock(ScheduleLock::Stages) || rs->stages.empty()) {
        return;
    }
    const int64_t y_ext = rnode.root_bounds[1].extent_est;
    const int64_t z_ext = rnode.root_bounds[2].extent_est;
    const int64_t c_ext = rnode.root_bounds[3].extent_est;
    if (y_ext < 32 || z_ext * c_ext < 4) {
        return;
    }

    std::vector<int> nested_subspace_prods;
    bool has_2d_reduction_prod = false;
    std::set<int> r_cone{rnode.topo_index};
    for (int pi = rnode.topo_index - 1; pi >= 0; --pi) {
        const FuncNode &pn = ctx.dag.nodes[static_cast<size_t>(pi)];
        if (pn.is_output || is_extern_func(pn) || pn.is_structural_cut ||
            pn.subgraph_id != rnode.subgraph_id || pn.consumers.empty()) {
            continue;
        }
        const bool all_in_rcone = std::all_of(
            pn.consumers.begin(), pn.consumers.end(), [&](const std::string &cn) {
                const FuncNode *cnode = ctx.dag.find_node(cn);
                return cnode != nullptr && r_cone.count(cnode->topo_index) > 0;
            });
        if (!all_in_rcone) {
            continue;
        }
        const FuncScheduleSpec &ps = base_tree.funcs[static_cast<size_t>(pi)];
        if (ps.has_lock(ScheduleLock::Placement)) {
            continue;
        }
        r_cone.insert(pi);
        if (ps.placement != PlacementKind::ComputeInline) {
            nested_subspace_prods.push_back(pi);
        }
        if (pn.root_bounds.size() < rnode.root_bounds.size() && pn.stages.size() >= 2) {
            has_2d_reduction_prod = true;
        }
    }
    if (!has_2d_reduction_prod) {
        return;
    }

    ScheduleTree inv_cand = base_tree;
    for (int pi : nested_subspace_prods) {
        clear_placement_anchors(inv_cand.funcs[static_cast<size_t>(pi)]);
    }

    StageScheduleSpec st0;
    st0.stage_index = 0;
    const int vlanes = natural_vector_lanes(rnode, ctx.hw_model.raw_profile);
    const TailStrategy x_tail = rnode.round_up_safe ? TailStrategy::RoundUp : TailStrategy::GuardWithIf;
    const std::string &vx = rnode.root_bounds[0].var;
    const std::string &vy = rnode.root_bounds[1].var;
    const std::string &vz = rnode.root_bounds[2].var;
    const std::string &vc = rnode.root_bounds[3].var;
    st0.splits.push_back({vy, "pg_inv_yo", "pg_inv_yi", 4, TailStrategy::GuardWithIf, false});
    if (vlanes >= 2 && rnode.root_bounds[0].extent_est >= vlanes) {
        st0.splits.push_back({vx, "pg_inv_xo", "pg_inv_xi", vlanes, x_tail, false});
        st0.bindings.push_back({"pg_inv_xi", LoopAnnotation::Vectorize, false});
        st0.reorder_vars = {"pg_inv_xi", vc, "pg_inv_xo", vz, "pg_inv_yi", "pg_inv_yo"};
    } else {
        st0.reorder_vars = {vx, vc, vz, "pg_inv_yi", "pg_inv_yo"};
    }
    for (size_t d = 4; d < rnode.root_bounds.size(); ++d) {
        st0.reorder_vars.insert(st0.reorder_vars.end() - 1, rnode.root_bounds[d].var);
    }
    if (c_ext >= 2 && c_ext <= 4 && rnode.root_bounds[3].is_constant) {
        st0.bindings.push_back({vc, LoopAnnotation::Unroll, false});
    }
    st0.bindings.push_back({"pg_inv_yo", LoopAnnotation::Parallel, false});

    if (tile_and_order_stage(inv_cand, ctx.dag, rnode.topo_index, std::move(st0))) {
        std::set<std::string> mutated{rnode.name};
        for (int pi : nested_subspace_prods) {
            const FuncNode &pn = ctx.dag.nodes[static_cast<size_t>(pi)];
            if (attach_compute_at(inv_cand, ctx.dag, pi, rnode.name, "pg_inv_yi",
                                  MemoryType::Auto, /*hoist=*/true)) {
                retile_attached(inv_cand.funcs[static_cast<size_t>(pi)], pn, ctx,
                                DominanceLatticeLevel::OuterTileComputeAt);
                mutated.insert(pn.name);
            }
        }
        emit_move(out, "TuneLoops:InvertBroadcast", rnode.name, std::move(inv_cand),
                  rnode.subgraph_id, std::move(mutated), ctx.tuning.tactics.invert_broadcast_priority,
                  "inverted outer broadcast dims (" + vz + ", " + vc +
                      ") inside spatial parallel strips to avoid redundant 2D producer evaluation",
                  ScheduleLock::Placement | ScheduleLock::Stages);
    }
}

// Co-tiles a sequential recurrence producer `P` (`blur`) with its transposed single consumer `C`
// (`transpose`): on CPU, fuses `P` into `C`'s parallel strips with double-vectorized `(vec x vec)`
// transpose micro-kernels; on GPU with `gpu_lanes`, tiles `C` `(warp x warp)` with `GPULane`,
// keeps `P` in `MemoryType::Heap` per block with unrolled scan steps, and stages `P.in(C)` in
// bank-conflict-free `GPUShared` (`align_modulus = warp + 1`).
void propose_transpose_scan_tiling(const TacticalContext &ctx,
                                   const ScheduleTree &base_tree,
                                   std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    if (is_gpu && !ctx.hw_model.caps.supports_gpu_lanes) {
        return;
    }
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    // Collect all eligible `(recurrence producer P, transposed consumer C)` pairs in the active
    // subgraph so multi-pass pipelines like `iir_blur` (`blur -> transpose -> blur$1 -> transpose$1`)
    // co-tile every pass together instead of leaving one recurrence at ComputeRoot.
    std::vector<std::pair<const FuncNode *, const FuncNode *>> pairs;
    for (const FuncNode &pnode : ctx.dag.nodes) {
        if (ctx.target_subgraph_id >= 0 && pnode.subgraph_id != ctx.target_subgraph_id) {
            continue;
        }
        if (pnode.is_output || is_extern_func(pnode) || pnode.consumers.size() != 1 ||
            pnode.root_bounds.size() < 2 || pnode.stages.size() < 2 ||
            !any_stage(pnode, [](const StageAnalysis &sa) { return sa.has_sequential_self_dep; })) {
            continue;
        }
        const FuncNode *cnode = ctx.dag.find_node(pnode.consumers[0]);
        if (!cnode || is_extern_func(*cnode) || cnode->stages.size() != 1 ||
            !cnode->stages[0].has_transposed_access || cnode->root_bounds.size() < 2) {
            continue;
        }
        const FuncScheduleSpec *pspec = base_tree.find_func(pnode.name);
        const FuncScheduleSpec *cspec = base_tree.find_func(cnode->name);
        if (!pspec || !cspec || pspec->placement != PlacementKind::ComputeRoot ||
            (cspec->placement != PlacementKind::ComputeRoot &&
             cspec->placement != PlacementKind::ComputeInline) ||
            pspec->has_lock(ScheduleLock::Placement) || pspec->has_lock(ScheduleLock::Stages) ||
            (cspec->placement == PlacementKind::ComputeInline &&
             cspec->has_lock(ScheduleLock::Placement)) ||
            cspec->has_lock(ScheduleLock::Stages) || cspec->has_lock(ScheduleLock::SplitFactors) ||
            has_upstream_attached_producers(base_tree, pnode.name) ||
            has_upstream_attached_producers(base_tree, cnode->name)) {
            continue;
        }
        pairs.emplace_back(&pnode, cnode);
    }
    if (pairs.empty()) {
        return;
    }

    if (!is_gpu) {
        for (int mult : {4, 2, 1}) {
            ScheduleTree cand = base_tree;
            std::set<std::string> mutated;
            std::string last_c;
            int last_sg = pairs.back().second->subgraph_id;
            int last_strip_y = 0;
            for (const auto &[p_ptr, cnode] : pairs) {
                const FuncNode &pnode = *p_ptr;
                const std::string &cx = cnode->root_bounds[0].var;
                const std::string &cy = cnode->root_bounds[1].var;
                const std::string &px = pnode.root_bounds[0].var;
                const int vec = std::clamp(natural_vector_lanes(*cnode, hw), 4, 16);
                const int p_vec = std::clamp(natural_vector_lanes(pnode, hw), 4, 16);
                const int strip_y = vec * mult;
                if (cnode->root_bounds[0].extent_est < static_cast<int64_t>(vec) * 2 ||
                    cnode->root_bounds[1].extent_est < static_cast<int64_t>(strip_y) * 2) {
                    continue;
                }
                if (FuncScheduleSpec *cfs_pre = cand.find_func(cnode->name);
                    cfs_pre && cfs_pre->placement == PlacementKind::ComputeInline) {
                    clear_placement_anchors(*cfs_pre);
                }
                StageScheduleSpec st_c;
                st_c.stage_index = 0;
                const TailStrategy cx_tail =
                    cnode->round_up_safe ? TailStrategy::RoundUp : TailStrategy::GuardWithIf;
                st_c.splits.push_back({cx, "pg_ts_xo", "pg_ts_xi", vec, cx_tail, false});
                st_c.bindings.push_back({"pg_ts_xi", LoopAnnotation::Vectorize, false});
                if (mult > 1) {
                    st_c.splits.push_back({cy, "pg_ts_yo", "pg_ts_ym", strip_y, TailStrategy::GuardWithIf, false});
                    st_c.splits.push_back({"pg_ts_ym", "pg_ts_ymo", "pg_ts_yi", vec, TailStrategy::GuardWithIf, false});
                    st_c.bindings.push_back({"pg_ts_yi", LoopAnnotation::Vectorize, false});
                    st_c.reorder_vars = {"pg_ts_xi", "pg_ts_yi", "pg_ts_ymo", "pg_ts_xo"};
                } else {
                    st_c.splits.push_back({cy, "pg_ts_yo", "pg_ts_yi", vec, TailStrategy::GuardWithIf, false});
                    st_c.bindings.push_back({"pg_ts_yi", LoopAnnotation::Vectorize, false});
                    st_c.reorder_vars = {"pg_ts_xi", "pg_ts_yi", "pg_ts_xo"};
                }
                std::string par_var = "pg_ts_yo";
                if (cnode->root_bounds.size() >= 3) {
                    const std::string &cz = cnode->root_bounds[2].var;
                    st_c.fuses.push_back({"pg_ts_yo", cz, "pg_ts_par"});
                    st_c.reorder_vars.push_back("pg_ts_par");
                    for (size_t d = 3; d < cnode->root_bounds.size(); ++d) {
                        st_c.reorder_vars.push_back(cnode->root_bounds[d].var);
                    }
                    par_var = "pg_ts_par";
                } else {
                    st_c.reorder_vars.push_back("pg_ts_yo");
                }
                st_c.bindings.push_back({par_var, LoopAnnotation::Parallel, false});

                if (!tile_and_order_stage(cand, ctx.dag, cnode->topo_index, std::move(st_c))) {
                    continue;
                }
                if (FuncScheduleSpec *cfs = cand.find_func(cnode->name)) {
                    cfs->tile_x = vec;
                    cfs->tile_y = strip_y;
                }
                if (!attach_compute_at(cand, ctx.dag, pnode.topo_index, cnode->name, par_var,
                                       MemoryType::Auto, /*hoist=*/false)) {
                    continue;
                }
                bool p_ok = true;
                if (FuncScheduleSpec *pfs = cand.find_func(pnode.name)) {
                    pfs->stages.clear();
                }
                for (const StageAnalysis &sa : pnode.stages) {
                    StageScheduleSpec pst;
                    pst.stage_index = sa.stage_index;
                    bool has_px = false;
                    for (const DimBound &db : sa.pure_dims) {
                        if (db.var == px) {
                            has_px = true;
                            break;
                        }
                    }
                    if (sa.is_pure) {
                        if (has_px && (sa.ops.total_alu_ops() > 0 || sa.ops.loads > 0) &&
                            strip_y >= p_vec) {
                            pst.splits.push_back({px, "pg_tsp_xo", "pg_tsp_xi", p_vec,
                                                  TailStrategy::GuardWithIf, false});
                            pst.bindings.push_back({"pg_tsp_xi", LoopAnnotation::Vectorize, false});
                            pst.reorder_vars = {"pg_tsp_xi", "pg_tsp_xo"};
                            for (const DimBound &db : sa.pure_dims) {
                                if (db.var != px) {
                                    pst.reorder_vars.push_back(db.var);
                                }
                            }
                        }
                    } else if (has_px && strip_y >= p_vec) {
                        pst.splits.push_back({px, "pg_tsu_xo", "pg_tsu_xi", p_vec,
                                              TailStrategy::GuardWithIf, false});
                        pst.bindings.push_back({"pg_tsu_xi", LoopAnnotation::Vectorize, false});
                        if (sa.has_sequential_self_dep && mult >= 2 && mult <= 4) {
                            pst.bindings.push_back({"pg_tsu_xo", LoopAnnotation::Unroll, false});
                        }
                        pst.reorder_vars = {"pg_tsu_xi", "pg_tsu_xo"};
                        for (const DimBound &rv : sa.rvars) {
                            pst.reorder_vars.push_back(rv.var);
                        }
                        for (const DimBound &db : sa.pure_dims) {
                            if (db.var != px) {
                                pst.reorder_vars.push_back(db.var);
                            }
                        }
                    }
                    if (!tile_and_order_stage(cand, ctx.dag, pnode.topo_index, std::move(pst))) {
                        p_ok = false;
                        break;
                    }
                }
                if (p_ok) {
                    mutated.insert(pnode.name);
                    mutated.insert(cnode->name);
                    last_c = cnode->name;
                    last_sg = cnode->subgraph_id;
                    last_strip_y = strip_y;
                }
            }
            if (!mutated.empty() && cand.structural_hash() != base_tree.structural_hash()) {
                emit_move(out, "TuneLoops:TransposeScanTiling", last_c, std::move(cand),
                          last_sg, std::move(mutated), prio,
                          "co-tiled sequential scan(s) inside " + std::to_string(last_strip_y) +
                              "-row double-vectorized transpose strips",
                          ScheduleLock::Placement | ScheduleLock::Stages | ScheduleLock::SplitFactors);
            }
        }
        return;
    }

    const int warp = ctx.hw_model.caps.warp_width;
    if (warp < 16) {
        return;
    }
    ScheduleTree cand = base_tree;
    std::set<std::string> mutated;
    std::string last_c;
    int last_sg = pairs.back().second->subgraph_id;
    const uint64_t shared_cap = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    for (const auto &[p_ptr, cnode] : pairs) {
        const FuncNode &pnode = *p_ptr;
        const std::string &cx = cnode->root_bounds[0].var;
        const std::string &cy = cnode->root_bounds[1].var;
        const std::string &px = pnode.root_bounds[0].var;
        if (cnode->root_bounds[0].extent_est < static_cast<int64_t>(warp) * 2 ||
            cnode->root_bounds[1].extent_est < static_cast<int64_t>(warp) * 2) {
            continue;
        }
        if (FuncScheduleSpec *cfs_pre = cand.find_func(cnode->name);
            cfs_pre && cfs_pre->placement == PlacementKind::ComputeInline) {
            clear_placement_anchors(*cfs_pre);
        }
        StageScheduleSpec st_c;
        st_c.stage_index = 0;
        st_c.splits.push_back({cx, "pg_ts_xo", "pg_ts_xi", warp, TailStrategy::GuardWithIf, false});
        st_c.splits.push_back({cy, "pg_ts_yo", "pg_ts_yi", warp, TailStrategy::GuardWithIf, false});
        st_c.reorder_vars = {"pg_ts_xi", "pg_ts_yi", "pg_ts_xo", "pg_ts_yo"};
        st_c.bindings.push_back({"pg_ts_xi", LoopAnnotation::GPULane, false});
        st_c.bindings.push_back({"pg_ts_yo", LoopAnnotation::GPUBlock, false});
        for (size_t d = 2; d < cnode->root_bounds.size(); ++d) {
            st_c.reorder_vars.push_back(cnode->root_bounds[d].var);
            if (d == 2) {
                st_c.bindings.push_back({cnode->root_bounds[d].var, LoopAnnotation::GPUBlock, false});
            }
        }
        if (!tile_and_order_stage(cand, ctx.dag, cnode->topo_index, std::move(st_c))) {
            continue;
        }
        if (FuncScheduleSpec *cfs = cand.find_func(cnode->name)) {
            cfs->tile_x = warp;
            cfs->tile_y = warp;
        }
        if (!attach_compute_at(cand, ctx.dag, pnode.topo_index, cnode->name, "pg_ts_yo",
                               MemoryType::Heap, /*hoist=*/false)) {
            continue;
        }
        bool p_ok = true;
        if (FuncScheduleSpec *pfs = cand.find_func(pnode.name)) {
            pfs->stages.clear();
        }
        for (const StageAnalysis &sa : pnode.stages) {
            StageScheduleSpec pst;
            pst.stage_index = sa.stage_index;
            bool has_px = false;
            for (const DimBound &db : sa.pure_dims) {
                if (db.var == px) {
                    has_px = true;
                    break;
                }
            }
            if (has_px) {
                pst.splits.push_back({px, "pg_tsp_xo", "pg_tsp_xi", warp, TailStrategy::GuardWithIf, false});
                pst.bindings.push_back({"pg_tsp_xi", LoopAnnotation::GPULane, false});
                pst.reorder_vars = {"pg_tsp_xi", "pg_tsp_xo"};
                for (const DimBound &rv : sa.rvars) {
                    if (sa.has_sequential_self_dep && rv.extent_est >= 16) {
                        pst.splits.push_back({rv.var, "pg_ts_ryo", "pg_ts_ryi", 8,
                                              TailStrategy::GuardWithIf, true});
                        pst.bindings.push_back({"pg_ts_ryi", LoopAnnotation::Unroll, true});
                        pst.reorder_vars.push_back("pg_ts_ryi");
                        pst.reorder_vars.push_back("pg_ts_ryo");
                    } else {
                        pst.reorder_vars.push_back(rv.var);
                    }
                }
                for (const DimBound &db : sa.pure_dims) {
                    if (db.var != px) {
                        pst.reorder_vars.push_back(db.var);
                    }
                }
            }
            if (!tile_and_order_stage(cand, ctx.dag, pnode.topo_index, std::move(pst))) {
                p_ok = false;
                break;
            }
        }
        if (!p_ok) {
            continue;
        }
        const uint64_t warp_tile_bytes =
            static_cast<uint64_t>(warp) * static_cast<uint64_t>(warp) *
            static_cast<uint64_t>((std::max)(1, pnode.bytes_per_point));
        if (warp_tile_bytes > 0 && warp_tile_bytes <= shared_cap &&
            !has_staging(cand.funcs[static_cast<size_t>(pnode.topo_index)], StagingKind::WrapEdge)) {
            StagingSpec wrap;
            wrap.kind = StagingKind::WrapEdge;
            wrap.consumer_funcs = {cnode->name};
            wrap.anchor_func = cnode->name;
            wrap.compute_at_var = "pg_ts_xo";
            wrap.memory_type = MemoryType::GPUShared;
            wrap.bx = warp;
            wrap.by = 1;
            wrap.vec_lanes = 1;
            wrap.align_modulus = warp + 1;
            wrap.est_bytes = warp_tile_bytes;
            wrap_stage_edge(cand, ctx.dag, pnode.topo_index, std::move(wrap));
        }
        mutated.insert(pnode.name);
        mutated.insert(cnode->name);
        last_c = cnode->name;
        last_sg = cnode->subgraph_id;
    }
    if (!mutated.empty() && cand.structural_hash() != base_tree.structural_hash()) {
        emit_move(out, "TuneLoops:TransposeScanTiling", last_c, std::move(cand),
                  last_sg, std::move(mutated), prio,
                  "co-tiled GPU warp-lane scan(s) in Heap with " + std::to_string(warp) + "x" +
                      std::to_string(warp) + " bank-conflict-free GPUShared transpose",
                  ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
    }
}

void propose_sliding_ring_fold(const TacticalContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<ScheduleMove> &out) {
    if (ctx.hw_model.caps.is_gpu) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    for (const FuncNode &node : ctx.dag.nodes) {
        if (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) {
            continue;
        }
        if (node.is_output || is_extern_func(node) || node.root_bounds.size() < 2) {
            continue;
        }
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->placement != PlacementKind::StoreAtComputeAt ||
            orig->has_lock(ScheduleLock::Storage)) {
            continue;
        }
        int64_t span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
        if (const FuncNode *hnode = ctx.dag.find_node(orig->compute_at_func)) {
            const FuncScheduleSpec *hspec = base_tree.find_func(hnode->name);
            if (hspec && !hspec->stages.empty()) {
                if (const auto inner_fp = compute_loop_footprint(
                        *hnode, ctx.trace, hspec->stages[0], orig->compute_at_var)) {
                    const std::vector<int64_t> hybox =
                        compute_exact_producer_box_extents(ctx.dag, node, *hnode, inner_fp->pure_box);
                    if (hybox.size() >= 2) {
                        span_y = (std::max)(span_y, hybox[1]);
                    }
                }
            }
        }
        if (span_y < ctx.tuning.tactics.min_sliding_span_y ||
            span_y > ctx.tuning.tactics.max_sliding_span_y) {
            continue;
        }
        int fold_f = 2;
        while (fold_f < span_y + 1 && fold_f < ctx.tuning.tactics.max_sliding_fold) {
            fold_f *= 2;
        }
        if (fold_f < span_y + 1 || node.root_bounds[1].extent_est <= fold_f * 2) {
            continue;
        }
        if (!orig->fold_storage.has_value()) {
            ScheduleTree cand = base_tree;
            if (attach_sliding_ring(cand, ctx.dag, node.topo_index,
                                    orig->store_at_func.empty() ? orig->compute_at_func : orig->store_at_func,
                                    orig->store_at_var, orig->compute_at_var,
                                    node.root_bounds[1].var, fold_f)) {
                emit_move(out, "TuneLoops:SlidingRingFold", node.name, cand,
                          node.subgraph_id, {node.name}, prio,
                          "folded sliding ring along " + node.root_bounds[1].var + " to " +
                              std::to_string(fold_f) + " rows to cap L1/L2 working set",
                          ScheduleLock::Storage);
                if (ctx.tuning.grammar.enable_cpu_async &&
                    ctx.hw_model.caps.supports_cpu_threads && node.stages.size() == 1) {
                    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                        fs->hoist_storage = false;
                        fs->async_producer = true;
                        emit_move(out, "TuneLoops:SlidingRingFold", node.name, std::move(cand),
                                  node.subgraph_id, {node.name}, prio,
                                  "folded sliding ring along " + node.root_bounds[1].var +
                                      " with async() producer-consumer overlap",
                                  ScheduleLock::Placement | ScheduleLock::Storage);
                    }
                }
            }
        } else if (!orig->async_producer && ctx.tuning.grammar.enable_cpu_async &&
                   ctx.hw_model.caps.supports_cpu_threads && node.stages.size() == 1) {
            ScheduleTree cand = base_tree;
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->hoist_storage = false;
                fs->async_producer = true;
                emit_move(out, "TuneLoops:SlidingRingFold", node.name, std::move(cand),
                          node.subgraph_id, {node.name}, prio,
                          "enabled async() producer-consumer overlap on folded sliding ring",
                          ScheduleLock::Placement);
            }
        }
    }
}

struct TileAxis {
    std::string dim;
    int FuncScheduleSpec::*tile;
    int FuncScheduleSpec::*cross_tile;
    int skip_split;
    int min_vectorized_factor;
    int min_factor;
    int max_factor;
    bool keep_inner_splits_divisible;
};

int propose_tile_axis_moves(const TacticalContext &ctx,
                            const ScheduleTree &base_tree,
                            const FuncScheduleSpec &orig,
                            const FuncNode &node,
                            const TileAxis &axis,
                            const HardwareModel &hw_model,
                            const TacticsConfig &ttune,
                            std::vector<ScheduleMove> &out) {
    const StageScheduleSpec &st0 = orig.stages[0];
    const int cur_tile = orig.*axis.tile;
    int split_idx = -1;
    for (size_t i = 0; i < st0.splits.size(); ++i) {
        if (static_cast<int>(i) == axis.skip_split) {
            continue;
        }
        const SplitDirective &sp = st0.splits[i];
        if (!sp.is_rvar && (sp.old_var == axis.dim || (cur_tile > 1 && sp.factor == cur_tile))) {
            split_idx = static_cast<int>(i);
            break;
        }
    }
    if (split_idx < 0) {
        return -1;
    }

    const SplitDirective &tile_sp = st0.splits[static_cast<size_t>(split_idx)];
    const int old_f = tile_sp.factor;
    const LoopAnnotation inner_ann = get_loop_annotation(st0, tile_sp.inner_var);
    const int inner_min = min_downstream_split_factor(st0, tile_sp.inner_var);
    const int min_f = (std::max)(inner_min, inner_ann == LoopAnnotation::Vectorize ?
                                                axis.min_vectorized_factor :
                                                axis.min_factor);

    for (int new_f : {(std::max)(1, old_f / 2), old_f * 2}) {
        if (new_f < min_f || new_f > axis.max_factor || new_f == old_f) {
            continue;
        }
        if (axis.keep_inner_splits_divisible && inner_min > 1 && (new_f % inner_min) != 0) {
            continue;
        }
        if (hw_model.caps.is_gpu && inner_ann == LoopAnnotation::GPULane &&
            new_f > hw_model.caps.warp_width) {
            continue;
        }
        if (hw_model.caps.is_gpu &&
            (inner_ann == LoopAnnotation::GPUThread || inner_ann == LoopAnnotation::GPULane)) {
            const int cross = (std::max)(1, orig.*axis.cross_tile);
            if (new_f * cross >
                (std::max)(ttune.min_gpu_threads_per_block, hw_model.caps.max_gpu_workgroup_threads)) {
                continue;
            }
        }
        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        if (update_stage_split_factor(cand, node.topo_index, st0.stage_index,
                                      static_cast<size_t>(split_idx), new_f, axis.tile, axis.dim)) {
            resync_gpu_shared_children(cand, node, ctx);
            emit_move(out, "TuneLoops:TileAndUnroll", node.name, std::move(cand), node.subgraph_id,
                      {node.name}, ttune.local_rewrite_priority,
                      "resized " + axis.dim + " tile split from " + std::to_string(old_f) +
                          " to " + std::to_string(new_f),
                      ScheduleLock::Stages | ScheduleLock::SplitFactors);
        }
    }
    return split_idx;
}

void propose_active_stage_unroll_moves(const TacticalContext &ctx,
                                       const ScheduleTree &base_tree,
                                       const FuncScheduleSpec &orig,
                                       const FuncNode &node,
                                       bool only_rvar_splits,
                                       std::vector<ScheduleMove> &out) {
    if (orig.has_lock(ScheduleLock::Stages) || orig.has_lock(ScheduleLock::SplitFactors)) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    const size_t target_stage_pos = orig.stages.size() > 1 ? (orig.stages.size() - 1) : 0;
    const StageScheduleSpec &active_st = orig.stages[target_stage_pos];

    int existing_unroll_split = -1;
    std::string existing_unroll_var;
    for (size_t i = 0; i < active_st.splits.size(); ++i) {
        const SplitDirective &sp = active_st.splits[i];
        if (only_rvar_splits && !sp.is_rvar) {
            continue;
        }
        if (get_loop_annotation(active_st, sp.inner_var) == LoopAnnotation::Unroll &&
            min_downstream_split_factor(active_st, sp.inner_var) == 1) {
            existing_unroll_split = static_cast<int>(i);
            existing_unroll_var = sp.inner_var;
            break;
        }
    }

    if (existing_unroll_split >= 0) {
        const SplitDirective &usp = active_st.splits[static_cast<size_t>(existing_unroll_split)];
        if (!usp.is_rvar) {
            for (const DimBound &db : node.root_bounds) {
                if (db.var == usp.old_var &&
                    db.extent_est == usp.factor &&
                    db.extent_est <= ctx.tuning.grammar.specialize_max_const_extent) {
                    // Preserve exact full-extent small-channel unrolls against partial splits
                    // (e.g. splitting a 3- or 4-channel axis by 2 with GuardWithIf).
                    existing_unroll_split = -2;
                    break;
                }
            }
        }
    }

    for (int u : {1, 2, 4}) {
        if (u == orig.unroll_factor) {
            continue;
        }
        if (existing_unroll_split == -2) {
            continue;
        }
        if (existing_unroll_split >= 0) {
            ScheduleTree cand = base_tree;
            StageScheduleSpec new_st = active_st;
            if (u == 1) {
                set_loop_annotation(new_st, existing_unroll_var, LoopAnnotation::Serial);
            } else {
                new_st.splits[static_cast<size_t>(existing_unroll_split)].factor = u;
                set_loop_annotation(new_st, existing_unroll_var, LoopAnnotation::Unroll);
            }
            if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(new_st))) {
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->unroll_factor = u;
                }
                resync_gpu_shared_children(cand, node, ctx);
                emit_move(out, "TuneLoops:TileAndUnroll", node.name, std::move(cand), node.subgraph_id,
                          {node.name}, prio,
                          u == 1 ? ("removed unroll on " + existing_unroll_var + " to reduce register pressure") :
                                   ("adjusted unroll factor on " + existing_unroll_var + " to " + std::to_string(u)),
                          ScheduleLock::Stages | ScheduleLock::SplitFactors);
            }
            continue;
        }
        if (u <= 1) {
            continue;
        }
        for (const std::string &rv : active_st.reorder_vars) {
            if (get_loop_annotation(active_st, rv) != LoopAnnotation::Serial ||
                is_fused_source_var(active_st, rv) ||
                is_var_referenced_externally(base_tree, node.name, rv)) {
                continue;
            }
            bool is_rvar = false;
            bool is_seq_rvar = false;
            classify_stage_loop_rvar(node, active_st.stage_index, rv, is_rvar, is_seq_rvar);
            if (is_seq_rvar || (only_rvar_splits && !is_rvar)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            StageScheduleSpec new_st = active_st;
            const std::string u_inner = rv + "_cd_ui";
            split_loop_in_place(new_st, rv, rv + "_cd_uo", u_inner, u, TailStrategy::GuardWithIf, is_rvar);
            set_loop_annotation(new_st, u_inner, LoopAnnotation::Unroll, is_rvar);
            if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(new_st))) {
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->unroll_factor = u;
                }
                emit_move(out, "TuneLoops:TileAndUnroll", node.name, std::move(cand), node.subgraph_id,
                          {node.name}, prio,
                          "unrolled " + rv + " by " + std::to_string(u) + "x for instruction-level parallelism",
                          ScheduleLock::Stages | ScheduleLock::SplitFactors);
            }
            break;
        }
    }
}

void propose_cegar_tile_and_unroll(const TacticalContext &ctx,
                                   const ScheduleTree &base_tree,
                                   const FuncNode &node,
                                   std::vector<ScheduleMove> &out) {
    const HardwareModel &hw_model = ctx.hw_model;
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const bool is_gpu = hw_model.caps.is_gpu;
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty() ||
        orig->has_lock(ScheduleLock::SplitFactors) || orig->has_lock(ScheduleLock::Stages) ||
        node.stages.empty() || node.stages[0].pure_dims.empty()) {
        return;
    }

    const int natural_v = cegar_lanes(node, hw_model);
    bool has_gpu_block_reg_link = is_gpu && orig->memory_type == MemoryType::Register;
    if (is_gpu && !has_gpu_block_reg_link) {
        for (const FuncScheduleSpec &fs : base_tree.funcs) {
            if (fs.placement == PlacementKind::ComputeAt &&
                fs.compute_at_func == node.name &&
                fs.memory_type == MemoryType::Register) {
                has_gpu_block_reg_link = true;
                break;
            }
        }
    }
    if (!has_gpu_block_reg_link) {
        const TileAxis x_axis{node.stages[0].pure_dims[0].var, &FuncScheduleSpec::tile_x,
                              &FuncScheduleSpec::tile_y, /*skip_split=*/-1,
                              /*min_vectorized_factor=*/natural_v, /*min_factor=*/2,
                              ttune.max_tile_x_factor,
                              /*keep_inner_splits_divisible=*/true};
        const int tx_split_idx =
            propose_tile_axis_moves(ctx, base_tree, *orig, node, x_axis, hw_model, ttune, out);
        if (node.stages[0].pure_dims.size() >= 2) {
            const TileAxis y_axis{node.stages[0].pure_dims[1].var, &FuncScheduleSpec::tile_y,
                                  &FuncScheduleSpec::tile_x, tx_split_idx,
                                  /*min_vectorized_factor=*/1, /*min_factor=*/1,
                                  ttune.max_tile_y_factor,
                                  /*keep_inner_splits_divisible=*/false};
            propose_tile_axis_moves(ctx, base_tree, *orig, node, y_axis, hw_model, ttune, out);
        }
    }
    propose_active_stage_unroll_moves(ctx, base_tree, *orig, node, has_gpu_block_reg_link, out);
}

void propose_cegar_utilization_moves(const TacticalContext &ctx,
                                     const ScheduleTree &base_tree,
                                     const FuncNode &node,
                                     const FuncProfileMetrics &metrics,
                                     std::vector<ScheduleMove> &out) {
    if (node.is_extern || ctx.hw_model.caps.is_gpu) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement != PlacementKind::ComputeRoot || orig->stages.empty()) {
        return;
    }
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    if (eff_threads <= 1) {
        return;
    }
    const SearchConfig &stune = ctx.tuning.search;
    const double eta = metrics.avg_active_threads > 0.0 ?
                           (metrics.avg_active_threads / static_cast<double>(eff_threads)) :
                           1.0;
    const bool underutilized = (eta < stune.cegar_low_utilization_ratio) ||
                               (metrics.parallel_tasks > 0 &&
                                static_cast<int>(metrics.parallel_tasks) < 2 * eff_threads);
    if (!underutilized) {
        return;
    }

    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    const StageScheduleSpec &st0 = orig->stages[0];
    if (!orig->has_lock(ScheduleLock::Stages) && st0.fuses.empty() && st0.reorder_vars.size() >= 3) {
        const std::string &v_inner = st0.reorder_vars[st0.reorder_vars.size() - 2];
        const std::string &v_outer = st0.reorder_vars.back();
        const LoopAnnotation a_inner = get_loop_annotation(st0, v_inner);
        const LoopAnnotation a_outer = get_loop_annotation(st0, v_outer);
        if (a_inner == LoopAnnotation::Serial &&
            (a_outer == LoopAnnotation::Parallel || a_outer == LoopAnnotation::Serial) &&
            !is_var_referenced_externally(base_tree, node.name, v_inner) &&
            !is_var_referenced_externally(base_tree, node.name, v_outer)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            StageScheduleSpec mst = st0;
            const std::string par_fused = v_outer + "_cegar_par";
            set_loop_annotation(mst, v_outer, LoopAnnotation::Serial);
            mst.fuses.push_back(FuseDirective{v_inner, v_outer, par_fused});
            mst.reorder_vars.pop_back();
            mst.reorder_vars.back() = par_fused;
            set_loop_annotation(mst, par_fused, LoopAnnotation::Parallel);
            if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(mst))) {
                emit_move(out, "TuneLoops:UtilizationAndTail", node.name, std::move(cand), node.subgraph_id,
                          {node.name}, prio,
                          "fused outer loops (" + v_inner + ", " + v_outer +
                              ") into parallel work to raise thread utilization",
                          ScheduleLock::Stages);
            }
        }
    }

    if (!orig->has_lock(ScheduleLock::Stages) && st0.stage_index == 0 && !ctx.hw_model.caps.sanitizer_active) {
        for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
            const SplitDirective &sp = st0.splits[sp_i];
            if (sp.is_rvar || sp.tail != TailStrategy::GuardWithIf) {
                continue;
            }
            int64_t dim_ext = 0;
            for (const DimBound &db : node.root_bounds) {
                if (db.var == sp.old_var) {
                    dim_ext = db.extent_est;
                    break;
                }
            }
            if (dim_ext < 2 * static_cast<int64_t>(sp.factor)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            StageScheduleSpec mst = st0;
            mst.splits[sp_i].tail = TailStrategy::ShiftInwards;
            if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(mst))) {
                emit_move(out, "TuneLoops:UtilizationAndTail", node.name, std::move(cand), node.subgraph_id,
                          {node.name}, prio,
                          "switched " + sp.old_var + " split tail from GuardWithIf to ShiftInwards to remove boundary branches",
                          ScheduleLock::Stages);
            }
        }
    }

    const int elem_bytes = (std::max)(1, !node.output_types.empty() ? node.output_types[0].bytes() : 4);
    const int natural_v = (std::max)(2, cegar_lanes(node, ctx.hw_model));
    const int cache_line_elems =
        (std::max)(natural_v,
                   (hw.cache_hierarchy.cache_line_bytes > 0 ?
                        hw.cache_hierarchy.cache_line_bytes :
                        64) /
                       elem_bytes);
    if (!node.is_output && !node.root_bounds.empty() && orig->align_modulus < cache_line_elems &&
        !orig->has_lock(ScheduleLock::Storage)) {
        ScheduleTree cand = base_tree;
        const std::string align_dim =
            !orig->storage_order.empty() ? orig->storage_order[0] : node.root_bounds[0].var;
        if (align_and_order_storage(cand, node.topo_index, {}, align_dim, cache_line_elems)) {
            emit_move(out, "TuneLoops:UtilizationAndTail", node.name, std::move(cand), node.subgraph_id,
                      {node.name}, prio,
                      "aligned storage along " + align_dim + " to " +
                          std::to_string(cache_line_elems) + "-element cache lines to prevent false sharing",
                      ScheduleLock::Storage);
        }
    }
}

void propose_cegar_vector_and_locality(const TacticalContext &ctx,
                                       const ScheduleTree &base_tree,
                                       const FuncNode &node,
                                       const FuncProfileMetrics &metrics,
                                       std::vector<ScheduleMove> &out) {
    if (node.is_extern) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }
    const double alu_per_byte = estimate_func_alu_per_byte(node, metrics);
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const SearchConfig &stune = ctx.tuning.search;
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    const bool is_scalarized =
        !is_gpu && (metrics.vector_loads == 0 && metrics.vector_stores == 0 && metrics.scalar_stores > 0);
    const bool high_alu = (metrics.bytes_loaded + metrics.bytes_stored > 0) &&
                          (alu_per_byte > stune.cegar_high_alu_per_byte);
    if (is_scalarized || high_alu) {
        if (is_scalarized && !node.is_output &&
            orig->placement == PlacementKind::ComputeAt &&
            !orig->compute_at_func.empty() && !orig->compute_at_var.empty()) {
            const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
            if (cons != nullptr && !cons->stages.empty()) {
                const auto &rvars = cons->stages[0].reorder_vars;
                auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
                if (it != rvars.end() && (it + 1) != rvars.end()) {
                    const std::string outer_var = *(it + 1);
                    if (!is_fused_source_var(cons->stages[0], outer_var) &&
                        rvars.back() != outer_var) {
                        ScheduleTree cand = base_tree;
                        clear_compute_with_links(cand, node.name);
                        if (attach_sliding_ring(cand, ctx.dag, node.topo_index, orig->compute_at_func,
                                                rvars.back(), outer_var, "", 0)) {
                            emit_move(out, "TuneLoops:VectorAndLocality", node.name, std::move(cand), node.subgraph_id,
                                      {node.name, orig->compute_at_func}, prio,
                                      "hoisted scalarized producer to StoreAtComputeAt at " +
                                          orig->compute_at_func + "." + outer_var + " to restore SIMD width",
                                      ScheduleLock::Placement | ScheduleLock::Storage);
                        }
                    }
                }
            }
        }
        if (!is_gpu) {
            const int natural_v = (std::max)(2, cegar_lanes(node, ctx.hw_model));
            const StageScheduleSpec &st0 = orig->stages[0];
            for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
                const SplitDirective &sp = st0.splits[sp_i];
                if (sp.is_rvar || get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
                    sp.factor <= natural_v || min_downstream_split_factor(st0, sp.inner_var) != 1) {
                    continue;
                }
                ScheduleTree cand = base_tree;
                clear_compute_with_links(cand, node.name);
                int FuncScheduleSpec::*tile_ptr = (orig->tile_x == sp.factor) ? &FuncScheduleSpec::tile_x : nullptr;
                if (update_stage_split_factor(cand, node.topo_index, st0.stage_index, sp_i, natural_v, tile_ptr)) {
                    emit_move(out, "TuneLoops:VectorAndLocality", node.name, std::move(cand), node.subgraph_id,
                              {node.name}, prio,
                              "trimmed vector split on " + sp.old_var + " from " + std::to_string(sp.factor) +
                                  " to native " + std::to_string(natural_v) + " lanes to cut register spills",
                              ScheduleLock::Stages | ScheduleLock::SplitFactors);
                }
                break;
            }
        }
    }

    if (!is_gpu && orig->placement == PlacementKind::ComputeRoot && !orig->has_lock(ScheduleLock::Stages) &&
        metrics.bytes_loaded + metrics.bytes_stored > 0 && alu_per_byte < stune.cegar_low_alu_per_byte) {
        const int natural_v = (std::max)(2, cegar_lanes(node, ctx.hw_model));
        if (!node.root_bounds.empty() && node.root_bounds[0].extent_est >= natural_v * 32) {
            const StageScheduleSpec &st0 = orig->stages[0];
            const std::string &x_var = node.root_bounds[0].var;
            for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
                const SplitDirective &sp = st0.splits[sp_i];
                if (sp.is_rvar || sp.old_var != x_var ||
                    get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
                    is_fused_source_var(st0, sp.outer_var) ||
                    is_var_referenced_externally(base_tree, node.name, sp.outer_var)) {
                    continue;
                }
                const int sub_factor = (std::max)(2, stune.cegar_l2_subtile_factor);
                if (node.root_bounds[0].extent_est >= static_cast<int64_t>(sp.factor * sub_factor * 2)) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    StageScheduleSpec mst = st0;
                    const std::string x_out = sp.outer_var + "_l2o";
                    split_loop_in_place(mst, sp.outer_var, x_out, sp.outer_var + "_l2i", sub_factor,
                                        st0.stage_index == 0 ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf,
                                        /*is_rvar=*/false);
                    for (LoopBinding &lb : mst.bindings) {
                        if (lb.var == sp.outer_var && lb.annotation == LoopAnnotation::Parallel) {
                            lb.var = x_out;
                        }
                    }
                    if (tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(mst))) {
                        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                            fs->tile_x = sp.factor * sub_factor;
                        }
                        emit_move(out, "TuneLoops:VectorAndLocality", node.name, std::move(cand), node.subgraph_id,
                                  {node.name}, prio,
                                  "sub-tiled " + x_var + " into " + std::to_string(sp.factor * sub_factor) +
                                      "-element L2 chunks to improve cache locality",
                                  ScheduleLock::Stages);
                    }
                }
                break;
            }
        }
    }
}

// Unified loop-nest tiling, folding, coarsening, vectorization, and tail-strategy tactic
// combining Phase 2 `CacheBlockTiling`, `GpuThreadCoarsening`, and `SlidingRingFold` with
// Phase 4 CEGAR `TileAndUnroll`, `UtilizationAndTail`, and `VectorAndLocality`.
std::string explain_applied(const ExplainContext &ctx, int func_idx) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
        return {};
    }
    const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
    if (spec.placement == PlacementKind::ComputeRoot && !spec.stages.empty()) {
        for (const SplitDirective &sp : spec.stages[0].splits) {
            if (sp.outer_var == "pg_inv_yo") {
                return "Inverts outer broadcast slice loops inside spatial strip parallelism to avoid redundant lower-dimensional producer work.";
            }
        }
    }
    return {};
}

std::string diagnose_missed(const ExplainContext &ctx, int func_idx) {
    if (ctx.hw_model.caps.is_gpu || func_idx < 0 ||
        static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
        static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
        return {};
    }
    const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
    const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
    if (is_extern_func(node) || node.root_bounds.size() < 2) {
        return {};
    }
    if (!node.is_output && spec.placement == PlacementKind::StoreAtComputeAt &&
        !spec.fold_storage.has_value()) {
        const int64_t span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
        if (span_y >= 2 && span_y <= ctx.tuning.tactics.max_sliding_span_y &&
            node.root_bounds[1].extent_est >= 32) {
            return "sliding window along " + node.root_bounds[1].var +
                   " has no explicit fold_storage; a power-of-two ring buffer bounds its L1/L2 footprint.";
        }
    }
    if (spec.placement == PlacementKind::ComputeRoot && !spec.stages.empty() &&
        spec.stages[0].splits.empty() && node.root_bounds[1].extent_est >= 64) {
        const uint64_t l1_budget = tier_budget_bytes(ctx, MemoryTierId::L1D);
        const uint64_t row_bytes =
            static_cast<uint64_t>((std::max<int64_t>)(1, node.root_bounds[0].extent_est)) *
            static_cast<uint64_t>((std::max)(1, node.bytes_per_point));
        if (row_bytes > l1_budget * 2) {
            return "large 2D root stage (row " + format_bytes(static_cast<double>(row_bytes)) +
                   " > L1D budget) has no spatial tiling splits.";
        }
    }
    return {};
}

void propose(const TacticalContext &ctx,
             const ScheduleTree &base_tree,
             std::vector<ScheduleMove> &out) {
    if (ctx.wants_seed()) {
        propose_sliding_ring_fold(ctx, base_tree, out);
        propose_cache_block_tiling(ctx, base_tree, out);
        propose_gpu_thread_coarsening(ctx, base_tree, out);
        propose_transpose_scan_tiling(ctx, base_tree, out);
        if (!ctx.hw_model.caps.is_gpu) {
            for (const FuncNode &rnode : ctx.dag.nodes) {
                if (ctx.target_subgraph_id >= 0 && rnode.subgraph_id != ctx.target_subgraph_id) {
                    continue;
                }
                propose_invert_broadcast(ctx, base_tree, rnode, out);
            }
        }
    }
    if (ctx.wants_cegar()) {
        for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
            if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
            const FuncProfileMetrics metrics = lookup_func_metrics(ctx, node.name);
            propose_cegar_utilization_moves(ctx, base_tree, node, metrics, out);
            propose_cegar_vector_and_locality(ctx, base_tree, node, metrics, out);
            propose_cegar_tile_and_unroll(ctx, base_tree, node, out);
        }
    }
}

}  // namespace

const TacticDef tune_loops_tactic{"TuneLoops",
                                  TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase | TacticTrigger::MemoryBound | TacticTrigger::ComputeBound | TacticTrigger::LowParallelism,
                                  propose,
                                  explain_applied,
                                  diagnose_missed};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
