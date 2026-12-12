#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "synthesis/Tiling.h"

#include <algorithm>
#include <set>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

bool cone_has_external_anchor(const ScheduleTree &base_tree, const FuncGraphInfo &dag, const std::set<int> &cone) {
    for (size_t fi = 0; fi < base_tree.funcs.size(); ++fi) {
        if (cone.count(static_cast<int>(fi)) > 0) {
            continue;
        }
        const FuncScheduleSpec &fs = base_tree.funcs[fi];
        if (fs.placement == PlacementKind::ComputeInline) {
            continue;
        }
        for (int ci : cone) {
            const std::string &cname = dag.nodes[static_cast<size_t>(ci)].name;
            if (fs.compute_at_func == cname || fs.store_at_func == cname) {
                return true;
            }
        }
    }
    return false;
}

class SchedulePyramidTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "SchedulePyramid";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GroupMerge;
    }

    std::string explain_applied(const ExplainContext &ctx, int func_idx) const override {
        if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (spec.placement == PlacementKind::ComputeAt && spec.compute_at_var == "pg_zc_par" &&
            spec.hoist_storage) {
            return "Hoisted into the outer slice-parallel loop (" + spec.compute_at_func +
                   ".pg_zc_par) so each 2D pyramid octave slice stays cache-resident per thread.";
        }
        if (spec.placement == PlacementKind::ComputeRoot && !spec.stages.empty()) {
            for (const FuseDirective &fu : spec.stages[0].fuses) {
                if (fu.fused_var == "pg_zc_par") {
                    return "Fuses outer slice dimensions (" + fu.var1 + ", " + fu.var2 +
                           ") for parallel per-slice pyramid execution.";
                }
            }
            for (const SplitDirective &sp : spec.stages[0].splits) {
                if (sp.outer_var == "pg_inv_yo") {
                    return "Inverts outer broadcast slice loops inside spatial strip parallelism to avoid redundant lower-dimensional producer work.";
                }
            }
        }
        return {};
    }

    std::string diagnose_missed(const ExplainContext &ctx, int func_idx) const override {
        if (ctx.hw_model.caps.is_gpu || func_idx < 0 ||
            static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (!node.is_output && node.has_slice_independent_pyramid && node.pyramid_octave >= 1 &&
            spec.placement == PlacementKind::ComputeRoot && node.root_bounds.size() >= 4) {
            return "slice-independent 4D pyramid octave is materialized at root instead of hoisted inside outer slice loops.";
        }
        return {};
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        if (ctx.hw_model.caps.is_gpu) {
            if (ctx.dag.max_pyramid_depth >= 2) {
                propose_gpu_pyramid_octaves(ctx, base_tree, out);
            }
            return;
        }
        for (const FuncNode &rnode : ctx.dag.nodes) {
            if (ctx.target_subgraph_id >= 0 && rnode.subgraph_id != ctx.target_subgraph_id) {
                continue;
            }
            propose_invert_broadcast(ctx, base_tree, rnode, out);
        }
        if (ctx.dag.max_pyramid_depth < 2) {
            return;
        }
        const uint64_t llc_cap = ctx.hw_model.memory.effective_budget(
            MemoryTierId::SLCOrLLC, ctx.hw_model.raw_profile.cache_hierarchy.l2_bytes_per_core * 2);
        for (const FuncNode &snode : ctx.dag.nodes) {
            if (ctx.target_subgraph_id >= 0 && snode.subgraph_id != ctx.target_subgraph_id) {
                continue;
            }
            propose_zc_hoist(ctx, base_tree, snode, llc_cap, out);
        }
        propose_cpu_pyramid_octave_layout(ctx, base_tree, out);
    }

private:
    // Coordinates GPU multi-octave pyramid roots with resolution-adaptive `(bx, by)` block
    // shapes (shrinking blocks on coarse octaves, 2x2 thread coarsening on fine octaves) and
    // proactive `never_partition_all()` to prevent `PartitionLoops` IR/PTX compile blowup.
    void propose_gpu_pyramid_octaves(const TacticalContext &ctx,
                                     const ScheduleTree &base_tree,
                                     std::vector<ScheduleMove> &out) const {
        const HardwareProfile &hw = ctx.hw_model.raw_profile;
        const int max_wg = (std::max)(32, ctx.hw_model.caps.max_gpu_workgroup_threads);
        ScheduleTree cand = base_tree;
        std::set<std::string> mutated;
        std::string first_target;
        int first_sg = 0;

        for (const FuncNode &node : ctx.dag.nodes) {
            if (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) {
                continue;
            }
            if (node.is_output || is_extern_func(node) || node.pyramid_octave < 1 ||
                node.stages.size() != 1 || !node.stages[0].is_pure ||
                node.root_bounds.size() < 2) {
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
            GPUCandidateConfig gcfg;
            gcfg.lattice_level = DominanceLatticeLevel::AllRoot;
            if (ext_x <= 64 || ext_y <= 64) {
                gcfg.bx = 8;
                gcfg.by = 8;
            } else if (ext_x <= 256 || ext_y <= 256) {
                gcfg.bx = 16;
                gcfg.by = 8;
            } else {
                gcfg.bx = 16;
                gcfg.by = 16;
                gcfg.coarsen_x = 2;
                gcfg.coarsen_y = 2;
            }
            if (gcfg.bx * gcfg.by > max_wg) {
                gcfg.by = (std::max)(1, max_wg / gcfg.bx);
            }
            FuncScheduleSpec scratch = *orig;
            apply_stage_schedules(scratch, node, ctx.trace, ctx.target, hw,
                                  CPUCandidateConfig{}, gcfg, ctx.tuning.grammar);
            bool applied = true;
            for (const StageScheduleSpec &st : scratch.stages) {
                if (!tile_and_order_stage(cand, ctx.dag, node.topo_index, st)) {
                    applied = false;
                    break;
                }
            }
            if (applied) {
                set_func_never_partition(cand, node.topo_index, true);
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->tile_x = scratch.tile_x;
                    fs->tile_y = scratch.tile_y;
                    fs->unroll_factor = scratch.unroll_factor;
                }
                if (first_target.empty()) {
                    first_target = node.name;
                    first_sg = node.subgraph_id;
                }
                mutated.insert(node.name);
            }
        }
        if (!mutated.empty() && cand.structural_hash() != base_tree.structural_hash()) {
            emit_move(out, std::string(name()) + ":GpuOctaveSchedule", first_target, std::move(cand),
                      first_sg, std::move(mutated), ctx.tuning.tactics.local_rewrite_priority,
                      "coordinated multi-octave GPU pyramid roots with resolution-adaptive blocks and never_partition_all",
                      ScheduleLock::Stages | ScheduleLock::SplitFactors);
        }
    }

    // Reorders small inner slice axes (`k` in 3D pyramid octaves like `local_laplacian`) innermost
    // in storage and disables boundary loop partitioning on multi-octave CPU pyramid roots.
    void propose_cpu_pyramid_octave_layout(const TacticalContext &ctx,
                                           const ScheduleTree &base_tree,
                                           std::vector<ScheduleMove> &out) const {
        ScheduleTree cand = base_tree;
        std::set<std::string> mutated;
        std::string first_target;
        int first_sg = 0;

        for (const FuncNode &node : ctx.dag.nodes) {
            if (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) {
                continue;
            }
            if (node.is_output || is_extern_func(node) || node.pyramid_octave < 1) {
                continue;
            }
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig || orig->placement != PlacementKind::ComputeRoot ||
                orig->has_lock(ScheduleLock::Storage)) {
                continue;
            }
            bool touched = false;
            if (!orig->never_partition_all && set_func_never_partition(cand, node.topo_index, true)) {
                touched = true;
            }
            if (node.root_bounds.size() == 3 && orig->storage_order.empty()) {
                const int64_t ext_k = node.root_bounds[2].extent_est;
                if (ext_k >= 2 && ext_k <= 16) {
                    const std::vector<std::string> pargs = get_pure_storage_args(node);
                    if (pargs.size() == 3) {
                        std::vector<std::string> order = {pargs[2], pargs[0], pargs[1]};
                        if (align_and_order_storage(cand, node.topo_index, order, {}, 0)) {
                            touched = true;
                        }
                    }
                }
            }
            if (touched) {
                if (first_target.empty()) {
                    first_target = node.name;
                    first_sg = node.subgraph_id;
                }
                mutated.insert(node.name);
            }
        }
        if (!mutated.empty() && cand.structural_hash() != base_tree.structural_hash()) {
            emit_move(out, std::string(name()) + ":CpuOctaveLayout", first_target, std::move(cand),
                      first_sg, std::move(mutated), ctx.tuning.tactics.local_rewrite_priority,
                      "reordered small slice axis innermost and set never_partition_all on CPU pyramid octaves",
                      ScheduleLock::Storage | ScheduleLock::Stages);
        }
    }
    void propose_invert_broadcast(const TacticalContext &ctx,
                                  const ScheduleTree &base_tree,
                                  const FuncNode &rnode,
                                  std::vector<ScheduleMove> &out) const {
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
            emit_move(out, std::string(name()) + ":InvertBroadcastOuter", rnode.name, std::move(inv_cand),
                      rnode.subgraph_id, std::move(mutated), ctx.tuning.tactics.invert_broadcast_priority,
                      "inverted outer broadcast dims (" + vz + ", " + vc +
                          ") inside spatial parallel strips to avoid redundant 2D producer evaluation",
                      ScheduleLock::Placement | ScheduleLock::Stages);
        }
    }

    static void collect_zc_pyramid_cone(const FuncGraphInfo &dag,
                                        const ScheduleTree &base_tree,
                                        const FuncNode &snode,
                                        uint64_t llc_cap,
                                        std::set<int> &cone,
                                        std::vector<int> &cone_members,
                                        bool &saw_pyramid_octave) {
        const int64_t z_ext = snode.root_bounds[2].extent_est;
        const int64_t c_ext = snode.root_bounds[3].extent_est;
        cone.insert(snode.topo_index);
        saw_pyramid_octave = (snode.pyramid_octave >= 1);

        for (int i = snode.topo_index - 1; i >= 0; --i) {
            const FuncNode &un = dag.nodes[static_cast<size_t>(i)];
            const bool is_octave0_multiscale_cut =
                (un.is_structural_cut && un.pyramid_octave == 0 &&
                 un.cut_reason == CutReason::MultiscaleBoundary);
            if (un.is_output || is_extern_func(un) || is_octave0_multiscale_cut ||
                un.root_bounds.size() != snode.root_bounds.size() ||
                un.root_bounds[2].extent_est != z_ext || un.root_bounds[3].extent_est != c_ext ||
                un.consumers.empty()) {
                continue;
            }
            const bool all_in_cone = std::all_of(
                un.consumers.begin(), un.consumers.end(), [&](const std::string &cn) {
                    const FuncNode *cnode = dag.find_node(cn);
                    return cnode != nullptr && cone.count(cnode->topo_index) > 0;
                });
            if (!all_in_cone) {
                continue;
            }
            const uint64_t slice_2d_bytes = static_cast<uint64_t>(
                std::max<int64_t>(1, un.estimated_root_bytes) / std::max<int64_t>(1, z_ext * c_ext));
            if (slice_2d_bytes > llc_cap / 2) {
                continue;
            }
            const FuncScheduleSpec *us = base_tree.find_func(un.name);
            if (!us || us->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            cone.insert(i);
            cone_members.push_back(i);
            if (un.pyramid_octave >= 1) {
                saw_pyramid_octave = true;
            }
        }
    }

    void propose_zc_hoist(const TacticalContext &ctx,
                          const ScheduleTree &base_tree,
                          const FuncNode &snode,
                          uint64_t llc_cap,
                          std::vector<ScheduleMove> &out) const {
        if (is_extern_func(snode) || snode.root_bounds.size() < 4 || snode.stages.size() != 1 ||
            !snode.stages[0].is_pure) {
            return;
        }
        const FuncScheduleSpec *ss = base_tree.find_func(snode.name);
        if (!ss || ss->placement != PlacementKind::ComputeRoot ||
            ss->has_lock(ScheduleLock::Stages) ||
            snode.root_bounds[2].extent_est * snode.root_bounds[3].extent_est < 4) {
            return;
        }

        std::set<int> cone;
        std::vector<int> cone_members;
        bool saw_pyramid_octave = false;
        collect_zc_pyramid_cone(ctx.dag, base_tree, snode, llc_cap, cone, cone_members, saw_pyramid_octave);
        if (cone_members.empty() || !saw_pyramid_octave ||
            cone_has_external_anchor(base_tree, ctx.dag, cone)) {
            return;
        }

        ScheduleTree zc_cand = base_tree;
        std::vector<int> hoist_members;
        for (int u_idx : cone_members) {
            FuncScheduleSpec &us = zc_cand.funcs[static_cast<size_t>(u_idx)];
            if (us.placement == PlacementKind::ComputeInline) {
                continue;
            }
            clear_placement_anchors(us);
            hoist_members.push_back(u_idx);
        }
        if (hoist_members.empty()) {
            return;
        }

        StageScheduleSpec st0;
        st0.stage_index = 0;
        const int vlanes = natural_vector_lanes(snode, ctx.hw_model.raw_profile);
        const TailStrategy s_tail = snode.round_up_safe ? TailStrategy::RoundUp : TailStrategy::GuardWithIf;
        if (vlanes >= 2 && snode.root_bounds[0].extent_est >= vlanes) {
            st0.splits.push_back(
                {snode.root_bounds[0].var, "pg_zc_xo", "pg_zc_xi", vlanes, s_tail, false});
            st0.bindings.push_back({"pg_zc_xi", LoopAnnotation::Vectorize, false});
            st0.reorder_vars = {"pg_zc_xi", "pg_zc_xo", snode.root_bounds[1].var,
                                snode.root_bounds[2].var, snode.root_bounds[3].var};
        } else {
            st0.reorder_vars = {snode.root_bounds[0].var, snode.root_bounds[1].var,
                                snode.root_bounds[2].var, snode.root_bounds[3].var};
        }
        for (size_t d = 4; d < snode.root_bounds.size(); ++d) {
            st0.reorder_vars.push_back(snode.root_bounds[d].var);
        }
        st0.fuses.push_back({snode.root_bounds[2].var, snode.root_bounds[3].var, "pg_zc_par"});
        st0.bindings.push_back({"pg_zc_par", LoopAnnotation::Parallel, false});
        if (!tile_and_order_stage(zc_cand, ctx.dag, snode.topo_index, std::move(st0))) {
            return;
        }

        std::set<std::string> mutated{snode.name};
        for (int u_idx : hoist_members) {
            const FuncNode &un = ctx.dag.nodes[static_cast<size_t>(u_idx)];
            if (!attach_compute_at(zc_cand, ctx.dag, u_idx, snode.name, "pg_zc_par",
                                   MemoryType::Auto, /*hoist=*/true)) {
                continue;
            }
            FuncScheduleSpec &us = zc_cand.funcs[static_cast<size_t>(u_idx)];
            us.stages.clear();
            if (un.stages.size() == 1 && un.stages[0].is_pure && !un.root_bounds.empty()) {
                const int u_vlanes = natural_vector_lanes(un, ctx.hw_model.raw_profile);
                if (u_vlanes >= 2 && un.root_bounds[0].extent_est >= 2) {
                    StageScheduleSpec ust0;
                    ust0.stage_index = 0;
                    const TailStrategy u_tail =
                        un.round_up_safe ? TailStrategy::RoundUp : TailStrategy::GuardWithIf;
                    ust0.splits.push_back(
                        {un.root_bounds[0].var, "pg_zcu_xo", "pg_zcu_xi", u_vlanes, u_tail, false});
                    ust0.bindings.push_back({"pg_zcu_xi", LoopAnnotation::Vectorize, false});
                    ust0.reorder_vars.push_back("pg_zcu_xi");
                    ust0.reorder_vars.push_back("pg_zcu_xo");
                    for (size_t d = 1; d < un.root_bounds.size(); ++d) {
                        ust0.reorder_vars.push_back(un.root_bounds[d].var);
                    }
                    us.stages.push_back(std::move(ust0));
                }
            } else {
                retile_attached(us, un, ctx, DominanceLatticeLevel::OuterTileComputeAt);
            }
            mutated.insert(un.name);
        }
        emit_move(out, std::string(name()), snode.name, std::move(zc_cand), snode.subgraph_id,
                  std::move(mutated), ctx.tuning.tactics.slice_pyramid_hoist_priority,
                  "hoisted multi-octave 4D pyramid inside fused parallel (" +
                      snode.root_bounds[2].var + ", " + snode.root_bounds[3].var +
                      ") slices so 2D octave slices stay cache-resident per thread",
                  ScheduleLock::Placement | ScheduleLock::Stages);
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_schedule_pyramid_tactic() {
    return std::make_unique<SchedulePyramidTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
