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
        if (ctx.dag.max_pyramid_depth < 2) {
            return;
        }
        if (ctx.hw_model.caps.is_gpu) {
            propose_gpu_pyramid_octaves(ctx, base_tree, out);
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

        auto has_resample_or_stencil_out = [&](const FuncNode &un) -> bool {
            for (const std::string &cn : un.consumers) {
                if (const FuncNode *cnode = ctx.dag.find_node(cn)) {
                    for (const EdgeFootprint &ef : cnode->incoming_edges) {
                        if (ef.producer_name == un.name &&
                            (ef.is_upsample || ef.is_downsample || !ef.is_pointwise)) {
                            return true;
                        }
                    }
                }
            }
            return false;
        };

        auto build_zc_hoist_for_host = [&](const FuncNode &host_node,
                                           const std::vector<int> &members_to_consider,
                                           const std::vector<int> &inline_above_host,
                                           const std::string &variant_suffix,
                                           double priority_delta) {
            ScheduleTree zc_cand = base_tree;
            std::set<std::string> mutated{host_node.name};
            for (int inl_idx : inline_above_host) {
                const FuncNode &in_n = ctx.dag.nodes[static_cast<size_t>(inl_idx)];
                if (!can_inline_func(in_n)) {
                    return;
                }
                FuncScheduleSpec &ispec = zc_cand.funcs[static_cast<size_t>(inl_idx)];
                if (ispec.has_lock(ScheduleLock::Placement)) {
                    return;
                }
                clear_placement_anchors(ispec);
                ispec.placement = PlacementKind::ComputeInline;
                ispec.stages.clear();
                mutated.insert(in_n.name);
            }

            // Ensure `host_node` itself is `ComputeRoot` (e.g. when lifting an inlined octave-1
            // pyramid node into the `pg_zc_par` host).
            {
                FuncScheduleSpec &hs = zc_cand.funcs[static_cast<size_t>(host_node.topo_index)];
                clear_placement_anchors(hs);
                hs.placement = PlacementKind::ComputeRoot;
            }

            std::vector<int> hoist_members;
            for (int u_idx : members_to_consider) {
                const FuncNode &un = ctx.dag.nodes[static_cast<size_t>(u_idx)];
                FuncScheduleSpec &us = zc_cand.funcs[static_cast<size_t>(u_idx)];
                const bool materialize_inlined_octave =
                    (us.placement == PlacementKind::ComputeInline && un.pyramid_octave >= 1 &&
                     has_resample_or_stencil_out(un));
                if (us.placement == PlacementKind::ComputeInline && !materialize_inlined_octave) {
                    continue;
                }
                clear_placement_anchors(us);
                hoist_members.push_back(u_idx);
            }
            if (hoist_members.empty()) {
                return;
            }

            const int vec_mult = (std::max)(1, ctx.tuning.tactics.pyramid_hoist_vec_mult);
            const int unroll_y = (std::max)(1, ctx.tuning.tactics.pyramid_hoist_unroll_y);
            auto make_slice_stage = [&](const FuncNode &n, const std::string &pfx, bool add_zc_par) {
                StageScheduleSpec st;
                st.stage_index = 0;
                const int nat_v = natural_vector_lanes(n, ctx.hw_model.raw_profile);
                const int target_v = (n.root_bounds[0].extent_est >= static_cast<int64_t>(nat_v) * vec_mult * 2) ?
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
                    st.splits.push_back({n.root_bounds[1].var, yo, yi, unroll_y, TailStrategy::GuardWithIf, false});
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
            };

            if (!tile_and_order_stage(zc_cand, ctx.dag, host_node.topo_index,
                                      make_slice_stage(host_node, "pg_zc", /*add_zc_par=*/true))) {
                return;
            }
            for (int u_idx : hoist_members) {
                const FuncNode &un = ctx.dag.nodes[static_cast<size_t>(u_idx)];
                if (!attach_compute_at(zc_cand, ctx.dag, u_idx, host_node.name, "pg_zc_par",
                                       MemoryType::Auto, /*hoist=*/true)) {
                    continue;
                }
                FuncScheduleSpec &us = zc_cand.funcs[static_cast<size_t>(u_idx)];
                us.stages.clear();
                if (un.stages.size() == 1 && un.stages[0].is_pure && un.root_bounds.size() >= 2) {
                    us.stages.push_back(make_slice_stage(un, "pg_zcu", /*add_zc_par=*/false));
                } else {
                    retile_attached(us, un, ctx, DominanceLatticeLevel::OuterTileComputeAt);
                }
                mutated.insert(un.name);
            }
            emit_move(out, "SchedulePyramid:SliceHoist" + variant_suffix, host_node.name,
                      std::move(zc_cand), host_node.subgraph_id, std::move(mutated),
                      ctx.tuning.tactics.slice_pyramid_hoist_priority + priority_delta,
                      "hoisted multi-octave 4D pyramid inside fused parallel (" +
                          host_node.root_bounds[2].var + ", " + host_node.root_bounds[3].var +
                          ") slices of " + host_node.name + " so 2D octave slices stay cache-resident per thread",
                      ScheduleLock::Placement | ScheduleLock::Stages);
        };

        // Variant 1: If `snode` is an octave-0 sink that can be inlined into its single consumer
        // (e.g. `cost_pyramid_pull0 -> filtered_cost -> argmin`), lift its octave-1 pyramid
        // producer (`cost_pyramid_pull1`, 4x smaller) to be the `pg_zc_par` host so the full-res
        // octave-0 pyramid volume never hits DRAM.
        if (snode.pyramid_octave == 0 && !snode.is_output && can_inline_func(snode) &&
            snode.consumers.size() == 1) {
            int oct1_host = -1;
            for (int u_idx : cone_members) {
                const FuncNode &un = ctx.dag.nodes[static_cast<size_t>(u_idx)];
                if (un.pyramid_octave == 1 && un.stages.size() == 1 && un.stages[0].is_pure &&
                    un.root_bounds.size() >= 4) {
                    if (oct1_host < 0 || u_idx > oct1_host) {
                        oct1_host = u_idx;
                    }
                }
            }
            if (oct1_host >= 0) {
                std::vector<int> above_oct1 = {snode.topo_index};
                std::vector<int> below_oct1;
                for (int u_idx : cone_members) {
                    if (u_idx == oct1_host) {
                        continue;
                    }
                    if (u_idx > oct1_host) {
                        above_oct1.push_back(u_idx);
                    } else {
                        below_oct1.push_back(u_idx);
                    }
                }
                if (!below_oct1.empty()) {
                    build_zc_hoist_for_host(ctx.dag.nodes[static_cast<size_t>(oct1_host)],
                                            below_oct1, above_oct1, "Octave1",
                                            ctx.tuning.tactics.local_rewrite_priority);
                }
            }
        }

        // Variant 2: Direct hoist into `snode` itself.
        build_zc_hoist_for_host(snode, cone_members, {}, "", 0.0);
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
