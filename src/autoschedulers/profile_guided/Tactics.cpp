#include "Tactics.h"

#include "GroupEval.h"
#include "RecomputeOrStore.h"
#include "Reduction.h"
#include "Tiling.h"
#include "WorkModel.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

std::vector<int> resolve_group_sinks(const FuncGraphInfo &dag, const ScheduleTree &tree) {
    const int n = static_cast<int>(dag.nodes.size());
    std::vector<int> sink(static_cast<size_t>(n), -1);
    for (int i = n - 1; i >= 0; --i) {
        const FuncNode &node = dag.nodes[static_cast<size_t>(i)];
        const FuncScheduleSpec *spec = tree.find_func(node.name);
        if (spec == nullptr) {
            continue;
        }
        if (node.is_output || spec->placement == PlacementKind::ComputeRoot) {
            sink[static_cast<size_t>(i)] = i;
        } else if (spec->placement == PlacementKind::ComputeAt ||
                   spec->placement == PlacementKind::StoreAtComputeAt) {
            if (const FuncNode *hn = dag.find_node(spec->compute_at_func)) {
                sink[static_cast<size_t>(i)] = sink[static_cast<size_t>(hn->topo_index)];
            }
        }
    }
    return sink;
}

bool find_root_host_anchors(const FuncNode &host_node,
                            const TraceReport *trace,
                            const ScheduleTree &tree,
                            bool is_gpu,
                            std::string *outer_anchor,
                            std::string *inner_anchor) {
    outer_anchor->clear();
    inner_anchor->clear();
    const FuncScheduleSpec *hspec = tree.find_func(host_node.name);
    if (hspec == nullptr || hspec->placement != PlacementKind::ComputeRoot || hspec->stages.empty()) {
        return false;
    }
    const SimulatedStage sim = simulate_stage_loops(host_node, trace, hspec->stages[0]);
    if (!sim.valid || sim.inner_to_outer.empty()) {
        return false;
    }
    if (is_gpu) {
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (sl.annotation == LoopAnnotation::GPUBlock) {
                *outer_anchor = sl.var;
                break;
            }
        }
        return !outer_anchor->empty();
    }
    int par_pos = -1;
    for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
        if (sim.inner_to_outer[k].annotation == LoopAnnotation::Parallel) {
            par_pos = k;
            *outer_anchor = sim.inner_to_outer[k].var;
            break;
        }
    }
    if (par_pos < 0) {
        *outer_anchor = sim.inner_to_outer.back().var;
        par_pos = static_cast<int>(sim.inner_to_outer.size()) - 1;
    }
    for (int k = par_pos - 1; k >= 0; --k) {
        if (!sim.inner_to_outer[k].is_rvar &&
            sim.inner_to_outer[k].annotation == LoopAnnotation::Serial) {
            *inner_anchor = sim.inner_to_outer[k].var;
            break;
        }
    }
    return !outer_anchor->empty();
}

// -----------------------------------------------------------------------------
// 1. GroupMergeTactic: Inline, ComputeAt / GPUShared, & Folded Sliding Windows
// -----------------------------------------------------------------------------
class GroupMergeTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "GroupMerge";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const std::vector<int> sink = resolve_group_sinks(ctx.dag, base_tree);

        std::vector<std::pair<int, int64_t>> root_prods;
        for (const FuncNode &node : ctx.dag.nodes) {
            if (node.is_output || is_extern_func(node)) {
                continue;
            }
            const FuncScheduleSpec *ps = base_tree.find_func(node.name);
            if (!ps || ps->placement != PlacementKind::ComputeRoot ||
                ps->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            bool zero_dim_scan = false;
            for (const StageAnalysis &sa : node.stages) {
                if (sa.algebra.scan.has_value() && sa.pure_dims.empty()) {
                    zero_dim_scan = true;
                    break;
                }
            }
            if (zero_dim_scan) {
                continue;
            }
            root_prods.emplace_back(node.topo_index,
                                    intermediate_sink_bytes(ctx.dag, base_tree, node.topo_index));
        }
        std::stable_sort(root_prods.begin(), root_prods.end(),
                         [](const auto &a, const auto &b) { return a.second > b.second; });

        int merge_prods_tried = 0;
        for (const auto &[p_idx, sink_bytes] : root_prods) {
            if (merge_prods_tried >= 8) {
                break;
            }
            const FuncNode &pnode = ctx.dag.nodes[static_cast<size_t>(p_idx)];
            const double saved_ns =
                static_cast<double>(sink_bytes) *
                    (2.0 / std::max(1.0, ctx.hw_model.costs.dram_bw_bytes_per_ns) +
                     ctx.hw_model.costs.alloc_ns_per_byte) +
                ctx.hw_model.costs.launch_or_barrier_ns;

            if (total_node_alu_ops(pnode) <= ctx.tuning.grammar.max_inlined_ast_ops * 2) {
                ScheduleTree inl = base_tree;
                if (prim_inline_func(inl, ctx.dag, p_idx)) {
                    out.push_back({std::string(name()), pnode.name, std::move(inl), -0.5 * saved_ns});
                }
            }

            const auto sites = collect_effective_read_sites(ctx.dag, base_tree, p_idx);
            int single_host = -1;
            bool multi_hosts = false;
            for (const auto &[c_idx, _st] : sites) {
                if (c_idx < 0 || c_idx >= static_cast<int>(sink.size()) || sink[static_cast<size_t>(c_idx)] < 0) {
                    multi_hosts = true;
                    break;
                }
                const int h = sink[static_cast<size_t>(c_idx)];
                if (single_host < 0) {
                    single_host = h;
                } else if (single_host != h) {
                    multi_hosts = true;
                    break;
                }
            }
            if (multi_hosts || single_host < 0 || single_host == p_idx ||
                !nothing_anchored_to(base_tree, pnode.name)) {
                continue;
            }
            bool has_scatter = false;
            for (const StageAnalysis &sa : pnode.stages) {
                if (sa.algebra.scatter.has_value()) {
                    has_scatter = true;
                    break;
                }
            }
            if (has_scatter) {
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
                std::vector<int64_t> cbox(hnode.root_bounds.size(), 1);
                if (!cbox.empty()) {
                    cbox[0] = std::min<int64_t>(32, hnode.root_bounds[0].extent_est);
                }
                if (cbox.size() >= 2) {
                    cbox[1] = std::min<int64_t>(8, hnode.root_bounds[1].extent_est);
                }
                const std::vector<int64_t> pbox =
                    compute_exact_producer_box_extents(ctx.dag, pnode, hnode, cbox);
                const uint64_t sh_bytes = compute_box_bytes(pnode, pbox);
                const uint64_t sh_cap = ctx.hw_model.memory.effective_budget(MemoryTierId::GPUShared, 24576ULL);
                if (sh_bytes > 0 && sh_bytes <= (sh_cap * 2) / 3) {
                    ScheduleTree sh_cand = base_tree;
                    if (prim_attach_compute_at(sh_cand, ctx.dag, p_idx, hnode.name, outer_var,
                                               MemoryType::GPUShared, /*hoist=*/false)) {
                        FuncScheduleSpec &ps = sh_cand.funcs[static_cast<size_t>(p_idx)];
                        GPUCandidateConfig gcfg;
                        gcfg.bx = 32;
                        gcfg.by = 8;
                        apply_canonical_tiling(ps, pnode, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                               CPUCandidateConfig{}, gcfg, ctx.tuning.grammar, &pbox);
                        apply_rdom_decomposition(ps, pnode, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                                 CPUCandidateConfig{}, gcfg, ctx.tuning.grammar, &pbox);
                        out.push_back({std::string(name()), pnode.name, std::move(sh_cand), -saved_ns});
                    }
                }
            } else {
                {
                    ScheduleTree tile_cand = base_tree;
                    const std::string &at_v = !inner_var.empty() ? inner_var : outer_var;
                    if (prim_attach_compute_at(tile_cand, ctx.dag, p_idx, hnode.name, at_v,
                                               MemoryType::Auto, /*hoist=*/!inner_var.empty())) {
                        FuncScheduleSpec &ps = tile_cand.funcs[static_cast<size_t>(p_idx)];
                        CPUCandidateConfig ccfg;
                        ccfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
                        apply_canonical_tiling(ps, pnode, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                               ccfg, GPUCandidateConfig{}, ctx.tuning.grammar);
                        apply_rdom_decomposition(ps, pnode, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                                 ccfg, GPUCandidateConfig{}, ctx.tuning.grammar);
                        out.push_back({std::string(name()), pnode.name, std::move(tile_cand), -0.8 * saved_ns});
                    }
                }
                const int64_t span_y = max_outgoing_stencil_span(ctx.dag, pnode, 1);
                if (!inner_var.empty() && pnode.root_bounds.size() >= 2 && span_y >= 2 && span_y <= 16) {
                    int fold_f = 2;
                    while (fold_f < span_y + 1 && fold_f < 32) {
                        fold_f *= 2;
                    }
                    ScheduleTree slide_cand = base_tree;
                    if (prim_attach_sliding_ring(slide_cand, ctx.dag, p_idx, hnode.name, outer_var,
                                                 inner_var, pnode.root_bounds[1].var, fold_f)) {
                        FuncScheduleSpec &ps = slide_cand.funcs[static_cast<size_t>(p_idx)];
                        CPUCandidateConfig ccfg;
                        ccfg.lattice_level = DominanceLatticeLevel::SlidingRing;
                        apply_canonical_tiling(ps, pnode, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                               ccfg, GPUCandidateConfig{}, ctx.tuning.grammar);
                        apply_rdom_decomposition(ps, pnode, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                                 ccfg, GPUCandidateConfig{}, ctx.tuning.grammar);
                        out.push_back({std::string(name()), pnode.name, std::move(slide_cand), -saved_ns});
                    }
                }
            }
        }
    }
};

// -----------------------------------------------------------------------------
// 2. GatherSplitConeTactic: Asymmetric Per-Edge Gather `SplitCone` (`clone_in`)
// -----------------------------------------------------------------------------
class GatherSplitConeTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "GatherSplitCone";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const std::vector<int> sink = resolve_group_sinks(ctx.dag, base_tree);
        const PipelineWork pwork = compute_pipeline_work(ctx.dag);
        std::set<std::pair<std::string, std::string>> sparse_gather_edges;
        for (const GatherWork &gw : pwork.gathers) {
            if (gw.points_if_recomputed < gw.points_at_root) {
                sparse_gather_edges.emplace(gw.producer, gw.consumer);
            }
        }

        for (const FuncNode &pnode : ctx.dag.nodes) {
            if (pnode.is_output || is_extern_func(pnode) || num_func_stages(pnode) != 1) {
                continue;
            }
            const FuncScheduleSpec *orig_ps = base_tree.find_func(pnode.name);
            if (!orig_ps || orig_ps->placement != PlacementKind::ComputeRoot ||
                orig_ps->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            const bool already_split = std::any_of(
                orig_ps->virtual_nodes.begin(), orig_ps->virtual_nodes.end(),
                [](const VirtualStageSpec &vn) { return vn.kind == VirtualNodeKind::SplitCone; });
            if (already_split) {
                continue;
            }

            std::vector<int64_t> prod_exts;
            for (const DimBound &db : pnode.root_bounds) {
                prod_exts.push_back(db.extent_est);
            }

            std::vector<const FuncNode *> gather_direct_consumers;
            for (const std::string &cname : pnode.consumers) {
                const FuncNode *cn = ctx.dag.find_node(cname);
                if (!cn) {
                    continue;
                }
                bool edge_gathers = sparse_gather_edges.count({pnode.name, cn->name}) > 0;
                for (const EdgeFootprint &ef : cn->incoming_edges) {
                    if (ef.producer_name != pnode.name) {
                        continue;
                    }
                    if (ef.has_data_dependent_gather) {
                        edge_gathers = true;
                        break;
                    }
                    for (size_t d = 0; d < ef.relation.dims.size() && d < prod_exts.size(); ++d) {
                        if (ef.relation.dims[d].is_data_dependent() &&
                            ef.relation.dims[d].distinct_exprs > 0 &&
                            ef.relation.dims[d].distinct_exprs < prod_exts[d]) {
                            edge_gathers = true;
                            break;
                        }
                    }
                    if (edge_gathers) {
                        break;
                    }
                }
                if (edge_gathers) {
                    gather_direct_consumers.push_back(cn);
                }
            }
            if (gather_direct_consumers.empty()) {
                continue;
            }

            if (gather_direct_consumers.size() == pnode.consumers.size()) {
                ScheduleTree inl_g = base_tree;
                if (prim_inline_func(inl_g, ctx.dag, pnode.topo_index)) {
                    out.push_back({std::string(name()), pnode.name, std::move(inl_g), -1e5});
                }
                continue;
            }

            if (pnode.consumers.size() >= 2) {
                ScheduleTree clone_cand = base_tree;
                bool added_clone = false;
                const int vlanes = is_gpu ? 1 : natural_vector_lanes(pnode, ctx.target, ctx.hw_model.raw_profile);
                for (const FuncNode *gcons : gather_direct_consumers) {
                    const int h_idx =
                        (gcons->topo_index >= 0 && gcons->topo_index < static_cast<int>(sink.size())) ?
                            sink[static_cast<size_t>(gcons->topo_index)] :
                            -1;
                    if (h_idx < 0 || h_idx == pnode.topo_index) {
                        continue;
                    }
                    const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(h_idx)];
                    std::string outer_var;
                    std::string inner_var;
                    if (!find_root_host_anchors(hnode, ctx.trace, base_tree, is_gpu, &outer_var, &inner_var)) {
                        continue;
                    }
                    const std::string comp_v = (!is_gpu && !inner_var.empty()) ? inner_var : outer_var;
                    const std::string store_v = (!is_gpu && !inner_var.empty()) ? outer_var : std::string{};
                    const MemoryType mem = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
                    if (prim_split_clone_cone(clone_cand, ctx.dag, pnode.topo_index,
                                              {gcons->name}, hnode.name, comp_v, store_v,
                                              mem, vlanes, /*hoist=*/!is_gpu)) {
                        added_clone = true;
                    }
                }
                if (added_clone) {
                    out.push_back({std::string(name()), pnode.name, std::move(clone_cand), -2e5});
                }
            }
        }
    }
};

// -----------------------------------------------------------------------------
// 3. SlicePyramidHoistTactic: 4D `(x, y, z, c)` Slice-Loop Pyramid Hoisting
// -----------------------------------------------------------------------------
class SlicePyramidHoistTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "SlicePyramidHoist";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        if (ctx.hw_model.caps.is_gpu || ctx.dag.max_pyramid_depth < 2) {
            return;
        }
        const uint64_t llc_cap = ctx.hw_model.memory.effective_budget(
            MemoryTierId::SLCOrLLC, ctx.hw_model.raw_profile.cache_hierarchy.l2_bytes_per_core * 2);

        for (const FuncNode &snode : ctx.dag.nodes) {
            if (is_extern_func(snode) || snode.root_bounds.size() < 4 || snode.stages.size() != 1) {
                continue;
            }
            const FuncScheduleSpec *ss = base_tree.find_func(snode.name);
            if (!ss || ss->placement != PlacementKind::ComputeRoot ||
                ss->has_lock(ScheduleLock::Stages)) {
                continue;
            }
            const int64_t z_ext = snode.root_bounds[2].extent_est;
            const int64_t c_ext = snode.root_bounds[3].extent_est;
            if (z_ext * c_ext < 4) {
                continue;
            }

            std::set<int> cone{snode.topo_index};
            std::vector<int> hoist_members;
            for (int i = snode.topo_index - 1; i >= 0; --i) {
                const FuncNode &un = ctx.dag.nodes[static_cast<size_t>(i)];
                if (un.is_output || is_extern_func(un) || un.root_bounds.size() != snode.root_bounds.size() ||
                    un.root_bounds[2].extent_est != z_ext || un.root_bounds[3].extent_est != c_ext ||
                    un.consumers.empty()) {
                    continue;
                }
                const bool all_in_cone = std::all_of(
                    un.consumers.begin(), un.consumers.end(), [&](const std::string &cn) {
                        const FuncNode *cnode = ctx.dag.find_node(cn);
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
                cone.insert(i);
                const FuncScheduleSpec *us = base_tree.find_func(un.name);
                if (us && us->placement == PlacementKind::ComputeRoot &&
                    !us->has_lock(ScheduleLock::Placement) &&
                    nothing_anchored_to(base_tree, un.name)) {
                    hoist_members.push_back(i);
                }
            }
            if (hoist_members.empty()) {
                continue;
            }

            ScheduleTree zc_cand = base_tree;
            StageScheduleSpec st0;
            st0.stage_index = 0;
            const int vlanes = natural_vector_lanes(snode, ctx.target, ctx.hw_model.raw_profile);
            if (vlanes >= 2 && snode.root_bounds[0].extent_est >= vlanes) {
                st0.splits.push_back(
                    {snode.root_bounds[0].var, "pg_zc_xo", "pg_zc_xi", vlanes, TailStrategy::GuardWithIf, false});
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
            if (!prim_tile_and_order_stage(zc_cand, ctx.dag, snode.topo_index, std::move(st0))) {
                continue;
            }

            for (int u_idx : hoist_members) {
                const FuncNode &un = ctx.dag.nodes[static_cast<size_t>(u_idx)];
                if (!prim_attach_compute_at(zc_cand, ctx.dag, u_idx, snode.name, "pg_zc_par",
                                            MemoryType::Auto, /*hoist=*/true)) {
                    continue;
                }
                FuncScheduleSpec &us = zc_cand.funcs[static_cast<size_t>(u_idx)];
                CPUCandidateConfig ccfg;
                ccfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
                apply_canonical_tiling(us, un, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                       ccfg, GPUCandidateConfig{}, ctx.tuning.grammar);
                apply_rdom_decomposition(us, un, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                         ccfg, GPUCandidateConfig{}, ctx.tuning.grammar);
            }
            out.push_back({std::string(name()), snode.name, std::move(zc_cand), -5e5});
        }
    }
};

// -----------------------------------------------------------------------------
// 4. ContractionMicroKernelTactic: Capability-Driven `MemoryType::Tile` WMMA/AMX & SME2
// -----------------------------------------------------------------------------
class ContractionMicroKernelTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "ContractionMicroKernel";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        for (const FuncNode &node : ctx.dag.nodes) {
            if (is_extern_func(node)) {
                continue;
            }
            const FuncScheduleSpec *fspec = base_tree.find_func(node.name);
            if (!fspec || fspec->has_lock(ScheduleLock::Stages)) {
                continue;
            }
            const Type out_t = widest_output_type(node);

            for (const StageAnalysis &sa : node.stages) {
                auto units = ctx.hw_model.caps.matching_units_for_stage(sa.algebra, out_t);
                for (const ComputeUnitSpec *unit : units) {
                    if (unit->kind == ComputeUnitKind::StreamingSIMD &&
                        fspec->placement != PlacementKind::ComputeInline) {
                        propose_sme_streaming_move(ctx, base_tree, node, sa, *unit, out);
                    } else if (unit->kind == ComputeUnitKind::MatrixTile &&
                               sa.stage_index == 1 && node.stages.size() == 2 &&
                               sa.pure_dims.size() == 2 && sa.rvars.size() == 1) {
                        propose_matrix_tile_move(ctx, base_tree, node, sa, *unit, out);
                    }
                }
            }
        }
    }

private:
    void propose_sme_streaming_move(const TacticalContext &ctx,
                                    const ScheduleTree &base_tree,
                                    const FuncNode &node,
                                    const StageAnalysis &sa,
                                    const ComputeUnitSpec &unit,
                                    std::vector<ScheduleMove> &out) const {
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig) {
            return;
        }
        const StageScheduleSpec *orig_st = nullptr;
        for (const StageScheduleSpec &st : orig->stages) {
            if (st.stage_index == sa.stage_index) {
                orig_st = &st;
                break;
            }
        }
        if (!orig_st || orig_st->rfactor.enabled || orig_st->use_atomic ||
            !orig_st->sme_streaming_var.empty()) {
            return;
        }

        const SimulatedStage sim = simulate_stage_loops(node, ctx.trace, *orig_st);
        if (!sim.valid || sim.inner_to_outer.size() < 2) {
            return;
        }
        std::string vec_var;
        std::string stream_var;
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (sl.annotation == LoopAnnotation::Vectorize) {
                vec_var = sl.var;
            } else if (sl.annotation == LoopAnnotation::Serial && !sl.is_rvar && stream_var.empty()) {
                stream_var = sl.var;
            }
        }
        if (vec_var.empty() || stream_var.empty()) {
            return;
        }

        const int elem_bits = std::max(8, node.bytes_per_point * 8);
        const int sme_lanes = std::max(2, unit.vector_bits / elem_bits);
        ScheduleTree cand = base_tree;
        StageScheduleSpec new_st = *orig_st;
        for (SplitDirective &sp : new_st.splits) {
            if (sp.inner_var == vec_var) {
                sp.factor = sme_lanes;
                sp.tail = TailStrategy::GuardWithIf;
            }
        }
        if (prim_tile_and_order_stage(cand, ctx.dag, node.topo_index, std::move(new_st)) &&
            prim_bind_execution_unit(
                cand, node.topo_index, sa.stage_index, {},
                {TargetDirective{TargetDirectiveKind::SMEStreaming, stream_var, unit.vector_bits}})) {
            out.push_back({std::string(name()) + ":" + unit.id, node.name, std::move(cand), -1e5});
        }
    }

    // Synthesizes a canonical `MemoryType::Tile` cooperative-matrix (CUDA WMMA) schedule on a 2D
    // bilinear MMA contraction `prod(x, y) += cast(acc, A) * cast(acc, B)` feeding a 1-to-1
    // pointwise output/epilogue `out(x, y) = ...`, matching `src/ExtractWMMAOperations.cpp`.
    void propose_matrix_tile_move(const TacticalContext &ctx,
                                  const ScheduleTree &base_tree,
                                  const FuncNode &prod_node,
                                  const StageAnalysis &upd_sa,
                                  const ComputeUnitSpec &unit,
                                  std::vector<ScheduleMove> &out) const {
        if (!ctx.hw_model.caps.is_gpu || prod_node.is_output || prod_node.consumers.size() != 1) {
            return;
        }
        const FuncNode *epilogue = ctx.dag.find_node(prod_node.consumers[0]);
        if (!epilogue || is_extern_func(*epilogue) || epilogue->stages.size() != 1 ||
            !epilogue->stages[0].rvars.empty() || epilogue->root_bounds.size() != 2) {
            return;
        }
        const FuncScheduleSpec *epi_spec = base_tree.find_func(epilogue->name);
        if (!epi_spec || epi_spec->placement != PlacementKind::ComputeRoot ||
            epi_spec->has_lock(ScheduleLock::Stages)) {
            return;
        }
        bool is_identity_edge = false;
        for (const EdgeFootprint &ef : epilogue->incoming_edges) {
            if (ef.producer_name == prod_node.name && ef.relation.is_pointwise_identity()) {
                is_identity_edge = true;
                break;
            }
        }
        if (!is_identity_edge) {
            return;
        }

        const int64_t ext_x = epilogue->root_bounds[0].extent_est;
        const int64_t ext_y = epilogue->root_bounds[1].extent_est;
        const int64_t ext_k = upd_sa.rvars[0].extent_est;
        if (ext_x < unit.tile_n || ext_y < unit.tile_m || ext_k < unit.tile_k) {
            return;
        }

        const int warps = (ext_x >= static_cast<int64_t>(unit.tile_n) * 2) ? 2 : 1;
        ScheduleTree cand = base_tree;

        // 1. Tile epilogue `out` into `(pg_mmxi [Vec], pg_mmyi [Vec], pg_xt [GPUThread if warps>1], pg_bx/by [GPUBlock])`.
        {
            const std::string &ox = epilogue->root_bounds[0].var;
            const std::string &oy = epilogue->root_bounds[1].var;
            StageScheduleSpec ost;
            ost.stage_index = 0;
            ost.splits.push_back({ox, "pg_bx", "pg_xi", unit.tile_n * warps, TailStrategy::GuardWithIf, false});
            ost.splits.push_back({"pg_xi", "pg_xt", "pg_mmxi", unit.tile_n, TailStrategy::GuardWithIf, false});
            ost.splits.push_back({oy, "pg_by", "pg_mmyi", unit.tile_m, TailStrategy::GuardWithIf, false});
            ost.reorder_vars = {"pg_mmxi", "pg_mmyi", "pg_xt", "pg_bx", "pg_by"};
            ost.bindings.push_back({"pg_mmxi", LoopAnnotation::Vectorize, false});
            ost.bindings.push_back({"pg_mmyi", LoopAnnotation::Vectorize, false});
            if (warps > 1) {
                ost.bindings.push_back({"pg_xt", LoopAnnotation::GPUThread, false});
            }
            ost.bindings.push_back({"pg_bx", LoopAnnotation::GPUBlock, false});
            ost.bindings.push_back({"pg_by", LoopAnnotation::GPUBlock, false});
            if (!prim_tile_and_order_stage(cand, ctx.dag, epilogue->topo_index, std::move(ost))) {
                return;
            }
        }

        // 2. Attach `prod` at `(epilogue, pg_xt)` in `MemoryType::Tile` and vectorize `(M, N, K)` fragment dims.
        if (!prim_attach_compute_at(cand, ctx.dag, prod_node.topo_index, epilogue->name, "pg_xt",
                                    MemoryType::Tile, /*hoist=*/false)) {
            return;
        }
        const std::string &px = prod_node.root_bounds[0].var;
        const std::string &py = prod_node.root_bounds[1].var;
        const std::string &rk = upd_sa.rvars[0].var;

        StageScheduleSpec pst0;
        pst0.stage_index = 0;
        pst0.splits.push_back({px, "pg_rxo", "pg_rxi", unit.tile_n, TailStrategy::GuardWithIf, false});
        pst0.splits.push_back({py, "pg_ryo", "pg_ryi", unit.tile_m, TailStrategy::GuardWithIf, false});
        pst0.reorder_vars = {"pg_rxi", "pg_ryi", "pg_rxo", "pg_ryo"};
        pst0.bindings = {{"pg_rxi", LoopAnnotation::Vectorize, false},
                         {"pg_ryi", LoopAnnotation::Vectorize, false}};

        StageScheduleSpec pst1;
        pst1.stage_index = 1;
        pst1.splits.push_back({px, "pg_uxo", "pg_urxi", unit.tile_n, TailStrategy::GuardWithIf, false});
        pst1.splits.push_back({py, "pg_uyo", "pg_uryi", unit.tile_m, TailStrategy::GuardWithIf, false});
        pst1.splits.push_back({rk, "pg_rro", "pg_rri", unit.tile_k, TailStrategy::GuardWithIf, true});
        pst1.reorder_vars = {"pg_rri", "pg_urxi", "pg_uryi", "pg_uxo", "pg_uyo", "pg_rro"};
        pst1.use_atomic = true;
        pst1.bindings = {{"pg_rri", LoopAnnotation::Vectorize, true},
                         {"pg_urxi", LoopAnnotation::Vectorize, false},
                         {"pg_uryi", LoopAnnotation::Vectorize, false}};

        if (prim_tile_and_order_stage(cand, ctx.dag, prod_node.topo_index, std::move(pst0)) &&
            prim_tile_and_order_stage(cand, ctx.dag, prod_node.topo_index, std::move(pst1))) {
            out.push_back({std::string(name()) + ":" + unit.id, prod_node.name, std::move(cand), -4e5});
        }
    }
};

// -----------------------------------------------------------------------------
// 5. ScatterPrivatizationTactic: `SelfWrapRoot` & `FactorReduction`
// -----------------------------------------------------------------------------
class ScatterPrivatizationTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "ScatterPrivatization";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        for (const FuncNode &node : ctx.dag.nodes) {
            if (node.is_output || is_extern_func(node)) {
                continue;
            }
            const FuncScheduleSpec *spec = base_tree.find_func(node.name);
            if (!spec || spec->placement != PlacementKind::ComputeRoot ||
                spec->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            bool has_scatter = false;
            for (const StageAnalysis &sa : node.stages) {
                if (sa.algebra.scatter.has_value()) {
                    has_scatter = true;
                    break;
                }
            }
            if (!has_scatter || spec->stages.empty()) {
                continue;
            }

            const bool already_wrapped = std::any_of(
                spec->virtual_nodes.begin(), spec->virtual_nodes.end(),
                [](const VirtualStageSpec &vn) { return vn.kind == VirtualNodeKind::SelfWrapRoot; });
            if (already_wrapped) {
                continue;
            }

            const SimulatedStage sim = simulate_stage_loops(node, ctx.trace, spec->stages[0]);
            if (!sim.valid || sim.inner_to_outer.empty()) {
                continue;
            }
            std::string outer_var;
            for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                const auto a = sim.inner_to_outer[k].annotation;
                if (a == LoopAnnotation::Parallel || a == LoopAnnotation::GPUBlock) {
                    outer_var = sim.inner_to_outer[k].var;
                    break;
                }
            }
            if (outer_var.empty()) {
                continue;
            }
            const MemoryType mem = ctx.hw_model.caps.is_gpu ? MemoryType::GPUShared : MemoryType::Stack;
            const int vlanes = natural_vector_lanes(node, ctx.target, ctx.hw_model.raw_profile);
            ScheduleTree cand = base_tree;
            if (prim_self_wrap_scatter(cand, ctx.dag, node.topo_index, outer_var, mem, vlanes)) {
                out.push_back({std::string(name()), node.name, std::move(cand), -1.5e5});
            }
        }
    }
};

// -----------------------------------------------------------------------------
// 6. BottleneckRefinementTactic: Telemetry-Guided Occupancy & Guard Fast Paths
// -----------------------------------------------------------------------------
class BottleneckRefinementTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "BottleneckRefinement";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        if (ctx.telemetry == nullptr || ctx.telemetry->empty()) {
            return;
        }
        std::vector<std::pair<int, uint64_t>> ranked;
        for (const auto &[fname, m] : *ctx.telemetry) {
            if (const FuncNode *fn = ctx.dag.find_node(fname)) {
                ranked.emplace_back(fn->topo_index, m.time_ns);
            }
        }
        std::stable_sort(ranked.begin(), ranked.end(),
                         [](const auto &a, const auto &b) { return a.second > b.second; });

        if (ctx.hw_model.caps.supports_cuda_max_registers && !ranked.empty()) {
            const int hot_idx = ranked[0].first;
            const FuncNode &hot = ctx.dag.nodes[static_cast<size_t>(hot_idx)];
            for (int regs : ctx.tuning.grammar.gpu_max_registers_candidates) {
                ScheduleTree cand = base_tree;
                if (prim_bind_execution_unit(
                        cand, hot_idx, 0, {}, {},
                        {TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", regs}})) {
                    out.push_back({std::string(name()) + ":max_regs", hot.name, std::move(cand), -1e4});
                }
            }
        }
    }
};

}  // namespace

void TacticRegistry::register_tactic(std::unique_ptr<ScheduleTactic> tactic) {
    if (tactic != nullptr) {
        tactics_.push_back(std::move(tactic));
    }
}

std::vector<ScheduleMove> TacticRegistry::propose_moves(const TacticalContext &ctx,
                                                        const ScheduleTree &base_tree) const {
    std::vector<ScheduleMove> raw_moves;
    for (const auto &tactic : tactics_) {
        tactic->propose(ctx, base_tree, raw_moves);
    }

    std::unordered_set<uint64_t> seen{base_tree.structural_hash()};
    std::vector<ScheduleMove> legal_moves;
    legal_moves.reserve(raw_moves.size());
    for (ScheduleMove &mv : raw_moves) {
        apply_hardware_binding_and_legality(
            mv.candidate, ctx.dag, ctx.trace, ctx.target, ctx.hw_model.raw_profile, ctx.tuning.grammar);
        if (seen.insert(mv.candidate.structural_hash()).second) {
            legal_moves.push_back(std::move(mv));
        }
    }

    std::stable_sort(legal_moves.begin(), legal_moves.end(),
                     [](const ScheduleMove &a, const ScheduleMove &b) {
                         return a.estimated_delta_ns < b.estimated_delta_ns;
                     });
    return legal_moves;
}

std::vector<ScheduleTree> TacticRegistry::propose_candidates(const TacticalContext &ctx,
                                                             const ScheduleTree &base_tree) const {
    std::vector<ScheduleMove> moves = propose_moves(ctx, base_tree);
    std::vector<ScheduleTree> out;
    out.reserve(moves.size());
    for (ScheduleMove &mv : moves) {
        out.push_back(std::move(mv.candidate));
    }
    return out;
}

const TacticRegistry &TacticRegistry::default_registry() {
    static const TacticRegistry reg = []() {
        TacticRegistry r;
        r.register_tactic(make_group_merge_tactic());
        r.register_tactic(make_gather_split_cone_tactic());
        r.register_tactic(make_slice_pyramid_hoist_tactic());
        r.register_tactic(make_contraction_micro_kernel_tactic());
        r.register_tactic(make_scatter_privatization_tactic());
        r.register_tactic(make_bottleneck_refinement_tactic());
        return r;
    }();
    return reg;
}

std::unique_ptr<ScheduleTactic> make_group_merge_tactic() {
    return std::make_unique<GroupMergeTactic>();
}

std::unique_ptr<ScheduleTactic> make_gather_split_cone_tactic() {
    return std::make_unique<GatherSplitConeTactic>();
}

std::unique_ptr<ScheduleTactic> make_slice_pyramid_hoist_tactic() {
    return std::make_unique<SlicePyramidHoistTactic>();
}

std::unique_ptr<ScheduleTactic> make_contraction_micro_kernel_tactic() {
    return std::make_unique<ContractionMicroKernelTactic>();
}

std::unique_ptr<ScheduleTactic> make_scatter_privatization_tactic() {
    return std::make_unique<ScatterPrivatizationTactic>();
}

std::unique_ptr<ScheduleTactic> make_bottleneck_refinement_tactic() {
    return std::make_unique<BottleneckRefinementTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
