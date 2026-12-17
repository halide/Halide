#include "proposals/MappingProposals.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "estimates/Estimates.h"
#include "proposals/Builders.h"
#include "schedule/Simulation.h"
#include "synthesis/Reduction.h"
#include "synthesis/StorageGPU.h"
#include "synthesis/TensorTiler.h"
#include "synthesis/Tiling.h"
#include "tactics/TacticSupport.h"
#include "util/Format.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr uint32_t kTuneLoopsTriggers =
    TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase |
    TacticTrigger::MemoryBound | TacticTrigger::ComputeBound | TacticTrigger::LowParallelism;

constexpr uint32_t kTileReductionTriggers =
    TacticTrigger::Seed | TacticTrigger::ComputeBound | TacticTrigger::MemoryBound;

constexpr uint32_t kParallelizeReductionTriggers =
    TacticTrigger::Seed | TacticTrigger::LowParallelism | TacticTrigger::ComputeBound |
    TacticTrigger::GatherScatter;

enum class MappingAlgebraKind : uint8_t {
    Pure = 0,
    Scan = 1,
    Contraction = 2,
    Scatter = 3,
};

MappingAlgebraKind classify_stage_algebra(const StageAnalysis &sa) {
    if (sa.is_pure && sa.rvars.empty()) {
        return MappingAlgebraKind::Pure;
    }
    if (sa.algebra.scan.has_value() || sa.has_sequential_self_dep) {
        return MappingAlgebraKind::Scan;
    }
    if (sa.algebra.scatter.has_value() || sa.has_scatter_store) {
        return MappingAlgebraKind::Scatter;
    }
    if (sa.algebra.contraction.has_value() || !sa.rvars.empty()) {
        return MappingAlgebraKind::Contraction;
    }
    return MappingAlgebraKind::Pure;
}

using ScanTransposePair = std::pair<const FuncNode *, const FuncNode *>;

struct MappingWalkState {
    bool is_gpu = false;
    bool want_loops = false;
    bool want_tile_red = false;
    bool want_par_red = false;
    int target_par = 2;
    uint64_t l1_budget = 0;
    uint64_t stack_budget = 0;
    uint64_t shared_budget = 0;
    int cache_block_count = 0;
    int gpu_coarsen_count = 0;
    std::vector<ScanTransposePair> scan_transpose_pairs;

    explicit MappingWalkState(const TacticContext &ctx)
        : is_gpu(ctx.hw_model.caps.is_gpu),
          want_loops(ctx.matches_triggers(kTuneLoopsTriggers)),
          want_tile_red(ctx.matches_triggers(kTileReductionTriggers)),
          want_par_red(ctx.matches_triggers(kParallelizeReductionTriggers)),
          target_par(is_gpu ? (std::max)(32, ctx.hw_model.caps.warp_width * 2) :
                              (std::max)(2, ctx.hw_model.raw_profile.core_topology.effective_threads())),
          l1_budget(tier_budget_bytes(ctx, MemoryTierId::L1D)),
          stack_budget(tier_budget_bytes(ctx, MemoryTierId::CPUStack)),
          shared_budget(tier_budget_bytes(ctx, MemoryTierId::GPUShared)) {
    }
};

// Walks forward from a contraction `node` through single-consumer pointwise pure intermediates
// in the same subgraph to find the realized `ComputeRoot` epilogue Func.
const FuncNode *find_contraction_epilogue_root(const FuncGraphInfo &dag,
                                               const ScheduleTree &base_tree,
                                               const FuncNode &node,
                                               int max_hops,
                                               std::vector<int> *inlined_hops_out = nullptr) {
    if (inlined_hops_out != nullptr) {
        inlined_hops_out->clear();
    }
    const FuncNode *cur = &node;
    for (int hop = 0; hop < (std::max)(1, max_hops); ++hop) {
        if (cur->consumers.size() != 1 || !all_outgoing_edges_pointwise(dag, *cur)) {
            return nullptr;
        }
        const FuncNode *next = dag.find_node(cur->consumers[0]);
        if (!next || is_extern_func(*next) || next->stages.size() != 1 ||
            next->subgraph_id != node.subgraph_id ||
            next->root_bounds.size() != node.root_bounds.size()) {
            return nullptr;
        }
        const FuncScheduleSpec *ns = base_tree.find_func(next->name);
        if (!ns) {
            return nullptr;
        }
        if (ns->placement == PlacementKind::ComputeRoot &&
            (next->is_output || next->is_structural_cut || next->consumers.size() != 1 ||
             !all_outgoing_edges_pointwise(dag, *next))) {
            return ns->has_lock(ScheduleLock::Stages) ? nullptr : next;
        }
        if (!can_inline_func(*next) || ns->has_lock(ScheduleLock::Placement)) {
            if (ns->placement == PlacementKind::ComputeRoot && !ns->has_lock(ScheduleLock::Stages)) {
                return next;
            }
            return nullptr;
        }
        if (inlined_hops_out != nullptr) {
            inlined_hops_out->push_back(next->topo_index);
        }
        cur = next;
    }
    return nullptr;
}

// -----------------------------------------------------------------------------
// Branch 1: Pure & Stage-0 Loop Mapping (`SlidingRingFold`, `CacheBlockTiling`,
//           `GpuThreadCoarsening`, `InvertBroadcast`)
// -----------------------------------------------------------------------------

void decide_sliding_ring_fold(const DecisionCursor &cursor,
                              const FuncNode &node,
                              const FuncScheduleSpec &orig) {
    const TacticContext &ctx = cursor.ctx;
    if (ctx.hw_model.caps.is_gpu || node.is_output || node.root_bounds.size() < 2 ||
        orig.placement != PlacementKind::StoreAtComputeAt || orig.has_lock(ScheduleLock::Storage)) {
        return;
    }
    int64_t span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
    if (const FuncNode *hnode = ctx.dag.find_node(orig.compute_at_func)) {
        const FuncScheduleSpec *hspec = cursor.base.find_func(hnode->name);
        if (hspec && !hspec->stages.empty()) {
            if (const auto inner_fp =
                    compute_loop_footprint(*hnode, ctx.trace, hspec->stages[0], orig.compute_at_var)) {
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
        return;
    }
    const int fold_f = compute_sliding_fold_factor(
        span_y + 1, node.root_bounds[1].extent_est, ctx.tuning.tactics.max_sliding_fold);
    if (fold_f == 0) {
        return;
    }

    const double base_delta = -0.15 * stage_est_ns(ctx, node);
    const std::string store_host = orig.store_at_func.empty() ? orig.compute_at_func : orig.store_at_func;
    const bool can_async = ctx.tuning.grammar.enable_cpu_async &&
                           ctx.hw_model.caps.supports_cpu_threads && node.stages.size() == 1 &&
                           !orig.has_lock(ScheduleLock::Placement);

    if (!orig.fold_storage.has_value()) {
        if (!orig.has_lock(ScheduleLock::Placement) && nothing_anchored_to(cursor.base, node.name)) {
            PlaceComputeAtOp fold_op = make_sliding_op(
                node.topo_index, store_host, orig.store_at_var, orig.compute_at_var,
                node.root_bounds[1].var, fold_f);
            cursor.emit("TuneLoops:SlidingRingFold", node, node.subgraph_id, base_delta,
                        "folded sliding ring along " + node.root_bounds[1].var + " to " +
                            std::to_string(fold_f) + " rows to cap L1/L2 working set",
                        {fold_op}, /*clear_compute_with=*/false, ScheduleLock::Storage, {node.name});
            if (can_async) {
                fold_op.async_producer = true;
                cursor.emit("TuneLoops:SlidingRingFold", node, node.subgraph_id, base_delta * 1.25,
                            "folded sliding ring along " + node.root_bounds[1].var +
                                " with async() producer-consumer overlap",
                            {std::move(fold_op)}, /*clear_compute_with=*/false,
                            ScheduleLock::Placement | ScheduleLock::Storage, {node.name});
            }
        }
    } else if (!orig.async_producer && can_async && nothing_anchored_to(cursor.base, node.name)) {
        cursor.emit("TuneLoops:SlidingRingFold", node, node.subgraph_id, base_delta,
                    "enabled async() producer-consumer overlap on folded sliding ring",
                    {make_sliding_op(node.topo_index, store_host, orig.store_at_var,
                                     orig.compute_at_var, orig.fold_storage->dim_var,
                                     orig.fold_storage->factor, /*async_producer=*/true)},
                    /*clear_compute_with=*/false, ScheduleLock::Placement, {node.name});
    }
}

void decide_root_tile_or_coarsen(const DecisionCursor &cursor,
                                 MappingWalkState &st,
                                 const FuncNode &node,
                                 const FuncScheduleSpec &orig) {
    const TacticContext &ctx = cursor.ctx;
    if (node.root_bounds.size() < 2 || orig.placement != PlacementKind::ComputeRoot ||
        orig.has_lock(ScheduleLock::Stages) || orig.has_lock(ScheduleLock::SplitFactors) ||
        has_upstream_attached_producers(cursor.base, node.name)) {
        return;
    }
    const int64_t ext_x = node.root_bounds[0].extent_est;
    const int64_t ext_y = node.root_bounds[1].extent_est;
    if (ext_x < 64 || ext_y < 32) {
        return;
    }
    const HardwareProfile &hw = ctx.hw_model.raw_profile;

    if (!st.is_gpu) {
        if (st.cache_block_count >= 4) {
            return;
        }
        const int nat_v = (std::max)(2, natural_vector_lanes(node, hw));
        const int bpp = (std::max)(1, node.bytes_per_point);
        const int active_bufs = (std::max)(2, static_cast<int>(node.producers.size()) + 1);
        const double tile_pts =
            static_cast<double>(st.l1_budget) / static_cast<double>(bpp * active_bufs);
        const int raw_side = (std::max)(nat_v * 2, static_cast<int>(std::sqrt((std::max)(16.0, tile_pts))));
        const int tx_l1 = (std::min)(static_cast<int>(ext_x / 2), ((raw_side + nat_v - 1) / nat_v) * nat_v);
        const int ty_l1 = std::clamp(
            static_cast<int>(tile_pts / (std::max)(1, tx_l1)), 8,
            static_cast<int>((std::min<int64_t>)(64, ext_y / 2)));

        const bool currently_2d = (orig.tile_x > nat_v * 2 && orig.tile_y > 1);
        CPUCandidateConfig ccfg;
        ccfg.lattice_level = FusionDepth::OuterTileComputeAt;
        ccfg.fuse_outer_parallel = true;
        std::string rationale;
        if (!currently_2d && tx_l1 >= nat_v * 2 && ty_l1 >= 8) {
            ccfg.tile_x = tx_l1;
            ccfg.tile_y = ty_l1;
            rationale = "switched to " + std::to_string(tx_l1) + "x" + std::to_string(ty_l1) +
                        " 2D L1D-sized tile (" + format_bytes(static_cast<double>(st.l1_budget)) +
                        " budget)";
        } else if (currently_2d) {
            ccfg.tile_x = 0;
            ccfg.tile_y = (std::max)(8, ty_l1);
            rationale = "switched to 1D " + std::to_string(ccfg.tile_y) +
                        "-row scanline strips for contiguous spatial streaming";
        } else {
            return;
        }
        std::vector<EditOp> edits =
            synthesize_stage_plan_edits(ctx, node, orig, ccfg, GPUCandidateConfig{});
        if (!edits.empty()) {
            cursor.emit("TuneLoops:CacheBlockTiling", node, node.subgraph_id,
                        -0.12 * stage_est_ns(ctx, node), std::move(rationale), std::move(edits),
                        /*clear_compute_with=*/false,
                        ScheduleLock::Stages | ScheduleLock::SplitFactors, {node.name});
            ++st.cache_block_count;
        }
        return;
    }

    if (st.gpu_coarsen_count >= 4 || orig.unroll_factor > 1) {
        return;
    }
    const int warp = (std::max)(16, ctx.hw_model.caps.warp_width);
    const int max_rdim = (std::max)(1, ctx.tuning.grammar.max_register_tile_dim);
    const int reg_cap = max_live_ssa_unroll(
        node, 0, hw, /*is_gpu=*/true, ctx.tuning.grammar.register_accum_utilization_cap);
    const int cxy = (std::min)({4, max_rdim, reg_cap >= 4 ? 2 : 1});
    const int bx = (std::min)(warp, 32);
    const int by = (std::max)(1, (std::min)(8, ctx.hw_model.caps.max_gpu_workgroup_threads / bx));
    if (cxy < 2 || ext_x < static_cast<int64_t>(bx) * cxy || ext_y < static_cast<int64_t>(by) * cxy) {
        return;
    }
    GPUCandidateConfig gcfg;
    gcfg.bx = bx;
    gcfg.by = by;
    gcfg.coarsen_x = cxy;
    gcfg.coarsen_y = cxy;
    gcfg.lattice_level = FusionDepth::OuterTileComputeAt;
    std::vector<EditOp> edits =
        synthesize_stage_plan_edits(ctx, node, orig, CPUCandidateConfig{}, gcfg);
    if (!edits.empty()) {
        cursor.emit("TuneLoops:GpuThreadCoarsening", node, node.subgraph_id,
                    -0.15 * stage_est_ns(ctx, node),
                    "applied " + std::to_string(cxy) + "x" + std::to_string(cxy) +
                        " per-thread coarsening over " + std::to_string(bx) + "x" +
                        std::to_string(by) + " blocks to amortize memory loads",
                    std::move(edits), /*clear_compute_with=*/false,
                    ScheduleLock::Stages | ScheduleLock::SplitFactors, {node.name});
        ++st.gpu_coarsen_count;
    }
}

void decide_invert_broadcast(const DecisionCursor &cursor,
                             const FuncNode &rnode,
                             const FuncScheduleSpec &rs) {
    const TacticContext &ctx = cursor.ctx;
    if (ctx.hw_model.caps.is_gpu || rnode.root_bounds.size() < 4 || rnode.stages.size() != 1 ||
        !rnode.stages[0].is_pure || rs.placement != PlacementKind::ComputeRoot ||
        rs.has_lock(ScheduleLock::Stages) || rs.stages.empty()) {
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
    int64_t saved_subspace_bytes = 0;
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
        const FuncScheduleSpec &ps = cursor.base.funcs[static_cast<size_t>(pi)];
        if (ps.has_lock(ScheduleLock::Placement)) {
            continue;
        }
        r_cone.insert(pi);
        if (ps.placement != PlacementKind::ComputeInline) {
            nested_subspace_prods.push_back(pi);
            saved_subspace_bytes += (std::max)(int64_t{64}, pn.estimated_root_bytes) * (z_ext * c_ext - 1);
        }
        if (pn.root_bounds.size() < rnode.root_bounds.size() && pn.stages.size() >= 2) {
            has_2d_reduction_prod = true;
        }
    }
    if (!has_2d_reduction_prod) {
        return;
    }

    std::vector<EditOp> edits;
    for (int pi : nested_subspace_prods) {
        edits.push_back(PlaceRootOp{pi, /*keep_loops=*/true});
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

    edits.push_back(SetStagePlanOp{rnode.topo_index, std::move(st0)});
    std::set<std::string> mutated{rnode.name};
    // Reverse-topo order (`nested_subspace_prods` was collected descending from `rnode.topo_index - 1`).
    for (int pi : nested_subspace_prods) {
        edits.push_back(make_compute_at_op(pi, rnode.name, "pg_inv_yi", MemoryType::Auto,
                                           /*hoist_storage=*/true, /*retile_after=*/true));
        mutated.insert(ctx.dag.nodes[static_cast<size_t>(pi)].name);
    }
    const double delta =
        materialization_delta_ns(ctx, saved_subspace_bytes, 1.0) - 0.5 * stage_est_ns(ctx, rnode);
    cursor.emit("TuneLoops:InvertBroadcast", rnode, rnode.subgraph_id, delta,
                "inverted outer broadcast dims (" + vz + ", " + vc +
                    ") inside spatial parallel strips to avoid redundant 2D producer evaluation",
                std::move(edits), /*clear_compute_with=*/false,
                ScheduleLock::Placement | ScheduleLock::Stages, std::move(mutated));
}

// -----------------------------------------------------------------------------
// Branch 2: `Scan` -> Transpose Co-Tiling (`TuneLoops:TransposeScanTiling`)
// -----------------------------------------------------------------------------

bool stage_has_pure_var(const StageAnalysis &sa, const std::string &var) {
    return std::any_of(sa.pure_dims.begin(), sa.pure_dims.end(),
                       [&](const DimBound &db) { return db.var == var; });
}

void maybe_record_scan_transpose_pair(const TacticContext &ctx,
                                      const ScheduleTree &base_tree,
                                      const FuncNode &pnode,
                                      const FuncScheduleSpec &pspec,
                                      std::vector<ScanTransposePair> &pairs) {
    if (pnode.is_output || pnode.consumers.size() != 1 || pnode.root_bounds.size() < 2 ||
        pnode.stages.size() < 2 || pspec.placement != PlacementKind::ComputeRoot ||
        pspec.has_lock(ScheduleLock::Placement) || pspec.has_lock(ScheduleLock::Stages) ||
        has_upstream_attached_producers(base_tree, pnode.name)) {
        return;
    }
    const FuncNode *cnode = ctx.dag.find_node(pnode.consumers[0]);
    const FuncScheduleSpec *cspec = cnode ? base_tree.find_func(cnode->name) : nullptr;
    if (!cnode || is_extern_func(*cnode) || cnode->stages.size() != 1 ||
        !cnode->stages[0].has_transposed_access || cnode->root_bounds.size() < 2 || !cspec ||
        (cspec->placement != PlacementKind::ComputeRoot &&
         cspec->placement != PlacementKind::ComputeInline) ||
        (cspec->placement == PlacementKind::ComputeInline &&
         cspec->has_lock(ScheduleLock::Placement)) ||
        cspec->has_lock(ScheduleLock::Stages) || cspec->has_lock(ScheduleLock::SplitFactors) ||
        has_upstream_attached_producers(base_tree, cnode->name)) {
        return;
    }
    pairs.emplace_back(&pnode, cnode);
}

bool append_cpu_transpose_scan_edits(const TacticContext &ctx,
                                     const ScheduleTree &base_tree,
                                     const FuncNode &pnode,
                                     const FuncNode &cnode,
                                     int mult,
                                     std::vector<EditOp> &edits,
                                     int &strip_y_out) {
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int vec = std::clamp(natural_vector_lanes(cnode, hw), 4, 16);
    const int p_vec = std::clamp(natural_vector_lanes(pnode, hw), 4, 16);
    const int strip_y = vec * mult;
    if (cnode.root_bounds[0].extent_est < static_cast<int64_t>(vec) * 2 ||
        cnode.root_bounds[1].extent_est < static_cast<int64_t>(strip_y) * 2) {
        return false;
    }
    if (const FuncScheduleSpec *cfs = base_tree.find_func(cnode.name);
        cfs && cfs->placement == PlacementKind::ComputeInline) {
        edits.push_back(PlaceRootOp{cnode.topo_index, /*keep_loops=*/true});
    }

    StageScheduleSpec st_c;
    st_c.stage_index = 0;
    const TailStrategy cx_tail = cnode.round_up_safe ? TailStrategy::RoundUp : TailStrategy::GuardWithIf;
    st_c.splits.push_back({cnode.root_bounds[0].var, "pg_ts_xo", "pg_ts_xi", vec, cx_tail, false});
    st_c.bindings.push_back({"pg_ts_xi", LoopAnnotation::Vectorize, false});
    if (mult > 1) {
        st_c.splits.push_back({cnode.root_bounds[1].var, "pg_ts_yo", "pg_ts_ym", strip_y,
                               TailStrategy::GuardWithIf, false});
        st_c.splits.push_back({"pg_ts_ym", "pg_ts_ymo", "pg_ts_yi", vec,
                               TailStrategy::GuardWithIf, false});
        st_c.reorder_vars = {"pg_ts_xi", "pg_ts_yi", "pg_ts_ymo", "pg_ts_xo"};
    } else {
        st_c.splits.push_back({cnode.root_bounds[1].var, "pg_ts_yo", "pg_ts_yi", vec,
                               TailStrategy::GuardWithIf, false});
        st_c.reorder_vars = {"pg_ts_xi", "pg_ts_yi", "pg_ts_xo"};
    }
    st_c.bindings.push_back({"pg_ts_yi", LoopAnnotation::Vectorize, false});

    std::string par_var = "pg_ts_yo";
    if (cnode.root_bounds.size() >= 3) {
        st_c.fuses.push_back({"pg_ts_yo", cnode.root_bounds[2].var, "pg_ts_par"});
        st_c.reorder_vars.push_back("pg_ts_par");
        for (size_t d = 3; d < cnode.root_bounds.size(); ++d) {
            st_c.reorder_vars.push_back(cnode.root_bounds[d].var);
        }
        par_var = "pg_ts_par";
    } else {
        st_c.reorder_vars.push_back("pg_ts_yo");
    }
    st_c.bindings.push_back({par_var, LoopAnnotation::Parallel, false});

    edits.push_back(SetStagePlanOp{cnode.topo_index, std::move(st_c), vec, strip_y});
    edits.push_back(make_compute_at_op(pnode.topo_index, cnode.name, par_var));

    const std::string &px = pnode.root_bounds[0].var;
    for (const StageAnalysis &sa : pnode.stages) {
        StageScheduleSpec pst;
        pst.stage_index = sa.stage_index;
        const bool vec_stage =
            stage_has_pure_var(sa, px) && strip_y >= p_vec &&
            (!sa.is_pure || sa.ops.total_alu_ops() > 0 || sa.ops.loads > 0);
        if (vec_stage) {
            const std::string pfx = sa.is_pure ? "pg_tsp" : "pg_tsu";
            pst.splits.push_back({px, pfx + "_xo", pfx + "_xi", p_vec, TailStrategy::GuardWithIf, false});
            pst.bindings.push_back({pfx + "_xi", LoopAnnotation::Vectorize, false});
            if (!sa.is_pure && sa.has_sequential_self_dep && mult >= 2 && mult <= 4) {
                pst.bindings.push_back({pfx + "_xo", LoopAnnotation::Unroll, false});
            }
            pst.reorder_vars = {pfx + "_xi", pfx + "_xo"};
            for (const DimBound &rv : sa.rvars) {
                pst.reorder_vars.push_back(rv.var);
            }
            for (const DimBound &db : sa.pure_dims) {
                if (db.var != px) {
                    pst.reorder_vars.push_back(db.var);
                }
            }
        }
        edits.push_back(SetStagePlanOp{pnode.topo_index, std::move(pst)});
    }
    strip_y_out = strip_y;
    return true;
}

bool append_gpu_transpose_scan_edits(const ScheduleTree &base_tree,
                                     const FuncNode &pnode,
                                     const FuncNode &cnode,
                                     int warp,
                                     uint64_t shared_cap,
                                     std::vector<EditOp> &edits) {
    if (cnode.root_bounds[0].extent_est < static_cast<int64_t>(warp) * 2 ||
        cnode.root_bounds[1].extent_est < static_cast<int64_t>(warp) * 2) {
        return false;
    }
    if (const FuncScheduleSpec *cfs = base_tree.find_func(cnode.name);
        cfs && cfs->placement == PlacementKind::ComputeInline) {
        edits.push_back(PlaceRootOp{cnode.topo_index, /*keep_loops=*/true});
    }
    StageScheduleSpec st_c;
    st_c.stage_index = 0;
    st_c.splits.push_back({cnode.root_bounds[0].var, "pg_ts_xo", "pg_ts_xi", warp,
                           TailStrategy::GuardWithIf, false});
    st_c.splits.push_back({cnode.root_bounds[1].var, "pg_ts_yo", "pg_ts_yi", warp,
                           TailStrategy::GuardWithIf, false});
    st_c.reorder_vars = {"pg_ts_xi", "pg_ts_yi", "pg_ts_xo", "pg_ts_yo"};
    st_c.bindings = {{"pg_ts_xi", LoopAnnotation::GPULane, false},
                     {"pg_ts_yo", LoopAnnotation::GPUBlock, false}};
    for (size_t d = 2; d < cnode.root_bounds.size(); ++d) {
        st_c.reorder_vars.push_back(cnode.root_bounds[d].var);
        if (d == 2) {
            st_c.bindings.push_back({cnode.root_bounds[d].var, LoopAnnotation::GPUBlock, false});
        }
    }
    edits.push_back(SetStagePlanOp{cnode.topo_index, std::move(st_c), warp, warp});
    edits.push_back(make_compute_at_op(pnode.topo_index, cnode.name, "pg_ts_yo", MemoryType::Heap));

    const std::string &px = pnode.root_bounds[0].var;
    for (const StageAnalysis &sa : pnode.stages) {
        StageScheduleSpec pst;
        pst.stage_index = sa.stage_index;
        if (stage_has_pure_var(sa, px)) {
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
        edits.push_back(SetStagePlanOp{pnode.topo_index, std::move(pst)});
    }

    const uint64_t warp_tile_bytes =
        static_cast<uint64_t>(warp) * static_cast<uint64_t>(warp) *
        static_cast<uint64_t>((std::max)(1, pnode.bytes_per_point));
    if (warp_tile_bytes > 0 && warp_tile_bytes <= shared_cap &&
        !has_staging(base_tree.funcs[static_cast<size_t>(pnode.topo_index)], StagingKind::WrapEdge)) {
        StagingSpec wrap;
        wrap.kind = StagingKind::WrapEdge;
        wrap.consumer_funcs = {cnode.name};
        wrap.anchor_func = cnode.name;
        wrap.compute_at_var = "pg_ts_xo";
        wrap.memory_type = MemoryType::GPUShared;
        wrap.bx = warp;
        wrap.by = 1;
        wrap.vec_lanes = 1;
        wrap.align_modulus = warp + 1;
        wrap.est_bytes = warp_tile_bytes;
        edits.push_back(AddStagingOp{pnode.topo_index, std::move(wrap)});
    }
    return true;
}

void emit_scan_transpose_proposals(const DecisionCursor &cursor, const MappingWalkState &st) {
    const TacticContext &ctx = cursor.ctx;
    if (st.scan_transpose_pairs.empty() || (st.is_gpu && !ctx.hw_model.caps.supports_gpu_lanes)) {
        return;
    }
    double saved_ns = 0.0;
    for (const auto &[p, c] : st.scan_transpose_pairs) {
        saved_ns += materialization_delta_ns(ctx, p->estimated_root_bytes, 1.0) -
                    0.25 * stage_est_ns(ctx, *c);
    }
    if (!st.is_gpu) {
        for (int mult : {4, 2, 1}) {
            std::vector<EditOp> edits;
            std::set<std::string> mutated;
            const FuncNode *last_c = nullptr;
            int last_strip_y = 0;
            for (const auto &[p_ptr, cnode] : st.scan_transpose_pairs) {
                if (append_cpu_transpose_scan_edits(
                        ctx, cursor.base, *p_ptr, *cnode, mult, edits, last_strip_y)) {
                    mutated.insert(p_ptr->name);
                    mutated.insert(cnode->name);
                    last_c = cnode;
                }
            }
            if (last_c != nullptr && !edits.empty()) {
                cursor.emit("TuneLoops:TransposeScanTiling", *last_c, last_c->subgraph_id, saved_ns,
                            "co-tiled sequential scan(s) inside " + std::to_string(last_strip_y) +
                                "-row double-vectorized transpose strips",
                            std::move(edits), /*clear_compute_with=*/false,
                            ScheduleLock::Placement | ScheduleLock::Stages |
                                ScheduleLock::SplitFactors,
                            std::move(mutated));
            }
        }
        return;
    }
    const int warp = ctx.hw_model.caps.warp_width;
    if (warp < 16) {
        return;
    }
    std::vector<EditOp> edits;
    std::set<std::string> mutated;
    const FuncNode *last_c = nullptr;
    for (const auto &[p_ptr, cnode] : st.scan_transpose_pairs) {
        if (append_gpu_transpose_scan_edits(
                cursor.base, *p_ptr, *cnode, warp, st.shared_budget, edits)) {
            mutated.insert(p_ptr->name);
            mutated.insert(cnode->name);
            last_c = cnode;
        }
    }
    if (last_c != nullptr && !edits.empty()) {
        cursor.emit("TuneLoops:TransposeScanTiling", *last_c, last_c->subgraph_id, saved_ns,
                    "co-tiled GPU warp-lane scan(s) in Heap with " + std::to_string(warp) + "x" +
                        std::to_string(warp) + " bank-conflict-free GPUShared transpose",
                    std::move(edits), /*clear_compute_with=*/false,
                    ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
                    std::move(mutated));
    }
}

// -----------------------------------------------------------------------------
// Branch 3: `Contraction` Compute Units, Register Blocking & Starved RFactor/Atomic
// -----------------------------------------------------------------------------

void decide_sme_streaming_unit(const DecisionCursor &cursor,
                               const FuncNode &node,
                               const FuncScheduleSpec &orig,
                               const StageAnalysis &sa,
                               const ComputeUnitSpec &unit) {
    const TacticContext &ctx = cursor.ctx;
    if (orig.placement != PlacementKind::ComputeRoot ||
        !nothing_anchored_to(cursor.base, node.name)) {
        return;
    }
    const StageScheduleSpec *orig_st = find_stage_spec(orig, sa.stage_index);
    if (!orig_st || orig_st->rfactor.enabled || orig_st->use_atomic ||
        !orig_st->sme_streaming_var().empty()) {
        return;
    }
    const SimulatedStage sim = simulate_stage_loops(node, ctx.trace, *orig_st);
    if (!sim.valid || sim.inner_to_outer.size() < 2) {
        return;
    }
    std::string vec_var, stream_var;
    for (const SimulatedLoop &sl : sim.inner_to_outer) {
        if (sl.annotation == LoopAnnotation::Parallel) {
            break;
        }
        if (sl.annotation == LoopAnnotation::Vectorize && vec_var.empty()) {
            vec_var = sl.var;
        }
        stream_var = sl.var;
    }
    if (vec_var.empty() || stream_var.empty() || stream_var == vec_var) {
        return;
    }

    const int elem_bits = (std::max)(8, node.bytes_per_point * 8);
    const int sme_lanes = (std::max)(2, unit.vector_bits / elem_bits);
    const auto &pdims = !sa.pure_dims.empty() ? sa.pure_dims : node.root_bounds;
    int64_t total_points = 1;
    for (const DimBound &db : pdims) {
        total_points *= (std::max<int64_t>)(1, db.extent_est);
    }
    for (const DimBound &rv : sa.rvars) {
        total_points *= (std::max<int64_t>)(1, rv.extent_est);
    }
    if (total_points < ctx.tuning.grammar.min_parallel_work_ops) {
        return;
    }
    int64_t vec_dim_ext = 0;
    for (const SplitDirective &sp : orig_st->splits) {
        if (sp.inner_var == vec_var && !sp.is_rvar) {
            for (const DimBound &db : pdims) {
                if (db.var == sp.old_var) {
                    vec_dim_ext = db.extent_est;
                    break;
                }
            }
            break;
        }
    }
    if (vec_dim_ext < sme_lanes) {
        return;
    }

    StageScheduleSpec new_st = *orig_st;
    for (SplitDirective &sp : new_st.splits) {
        if (sp.inner_var == vec_var && !sp.is_rvar && sp.factor < sme_lanes) {
            sp.factor = sme_lanes;
            sp.tail = TailStrategy::GuardWithIf;
        }
    }
    cursor.emit(
        "TileReduction:" + unit.id, node, node.subgraph_id,
        compute_unit_delta_ns(ctx, node, unit),
        "enabled " + std::to_string(unit.vector_bits) + "-bit SME2 streaming on loop " + stream_var,
        {SetStagePlanOp{node.topo_index, std::move(new_st)},
         make_stage_dir_op(node.topo_index, sa.stage_index,
                           TargetDirective{TargetDirectiveKind::SMEStreaming, stream_var,
                                           unit.vector_bits})},
        /*clear_compute_with=*/false, ScheduleLock::Stages, {node.name});
}

void decide_nd_gpu_matrix_tile(const DecisionCursor &cursor,
                               const MappingWalkState &st,
                               const FuncNode &prod_node,
                               const StageAnalysis &upd_sa,
                               const ComputeUnitSpec &unit) {
    const TacticContext &ctx = cursor.ctx;
    if (!st.is_gpu || prod_node.root_bounds.size() != 3 || upd_sa.rvars.empty() ||
        prod_node.consumers.size() != 1) {
        return;
    }
    const int tn = unit.tile_n;
    const int tm = unit.tile_m;
    const int tk = unit.tile_k;
    if (tn < 2 || tm < 2 || tk < 2 || upd_sa.rvars[0].extent_est < tk ||
        (upd_sa.rvars[0].extent_est % tk) != 0) {
        return;
    }
    std::vector<std::string> extra_rvars;
    for (size_t ri = 1; ri < upd_sa.rvars.size(); ++ri) {
        if (upd_sa.rvars[ri].extent_est < 1) {
            return;
        }
        extra_rvars.push_back(upd_sa.rvars[ri].var);
    }
    const FuncNode *pad_node = nullptr;
    for (const std::string &in_name : prod_node.producers) {
        const FuncNode *in_node = ctx.dag.find_node(in_name);
        if (in_node && in_node->has_boundary_clamp_select) {
            if (pad_node != nullptr || in_node->subgraph_id != prod_node.subgraph_id ||
                in_node->consumers.size() != 1 || in_node->root_bounds.size() != 3 ||
                in_node->stages.size() != 1) {
                return;
            }
            pad_node = in_node;
        }
    }
    std::vector<int> epilogue_hops;
    const FuncNode *epi_node = find_contraction_epilogue_root(
        ctx.dag, cursor.base, prod_node,
        ctx.tuning.func_graph.max_contraction_epilogue_hops, &epilogue_hops);
    if (!epi_node || epi_node->root_bounds.size() != 3 ||
        (epi_node->is_output &&
         (!epi_node->root_bounds[0].is_constant || !epi_node->root_bounds[1].is_constant))) {
        return;
    }
    const FuncScheduleSpec *epi_spec = cursor.base.find_func(epi_node->name);
    if (!epi_spec || epi_spec->placement != PlacementKind::ComputeRoot ||
        epi_spec->has_lock(ScheduleLock::Stages) || epi_spec->has_lock(ScheduleLock::Placement)) {
        return;
    }
    const int64_t ext_c = epi_node->root_bounds[0].extent_est;
    const int64_t ext_x = epi_node->root_bounds[1].extent_est;
    if (ext_c < static_cast<int64_t>(tn) * 2 || (ext_c % tn) != 0 || ext_x < tm) {
        return;
    }
    for (size_t d = 0; d < 3; ++d) {
        if (prod_node.root_bounds[d].extent_est != epi_node->root_bounds[d].extent_est) {
            return;
        }
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int warp = (std::max)(1, hw.gpu.warp_or_simdgroup_width);
    const std::string &oc = epi_node->root_bounds[0].var;
    const std::string &ox = epi_node->root_bounds[1].var;
    const std::string &oy = epi_node->root_bounds[2].var;
    const std::string &pc = prod_node.root_bounds[0].var;
    const std::string &px = prod_node.root_bounds[1].var;
    const std::string &py = prod_node.root_bounds[2].var;

    struct TileShape {
        int tiles_n;
        int tiles_m;
        int warps;
    };
    const std::vector<TileShape> candidates = {
        {4, 1, 4}, {4, 2, 4}, {2, 2, 4}, {2, 1, 4}, {2, 2, 2}, {2, 1, 2}};
    int emitted = 0;
    for (const TileShape &sh : candidates) {
        if (emitted >= ctx.tuning.tactics.accumulator_blocking_max_gpu_shapes) {
            break;
        }
        const int block_c = tn * sh.tiles_n * sh.warps;
        const int block_x = tm * sh.tiles_m;
        if (block_c > ext_c || (ext_c % block_c) != 0 || block_x > ext_x ||
            block_c < warp || (block_c % warp) != 0) {
            continue;
        }
        const int cw = block_c / warp;
        if ((cw < sh.warps && ((sh.warps % cw) != 0 || (block_x % (sh.warps / cw)) != 0)) ||
            (cw > sh.warps && (cw % sh.warps) != 0)) {
            continue;
        }
        const uint64_t bridge_bytes =
            static_cast<uint64_t>(block_c) * static_cast<uint64_t>(block_x) *
            static_cast<uint64_t>((std::max)(1, prod_node.bytes_per_point));
        if (bridge_bytes == 0 || bridge_bytes > st.shared_budget) {
            continue;
        }
        std::vector<int64_t> pad_box;
        if (pad_node != nullptr) {
            const uint64_t max_sh =
                hw.gpu.threadgroup_memory_bytes > 0 ?
                    static_cast<uint64_t>(hw.gpu.threadgroup_memory_bytes) :
                    st.shared_budget;
            pad_box = compute_exact_producer_box_extents(
                ctx.dag, *pad_node, prod_node, {static_cast<int64_t>(block_c), static_cast<int64_t>(block_x), 1});
            const uint64_t pad_bytes = compute_box_bytes(*pad_node, pad_box);
            if (pad_box.size() != 3 || pad_bytes == 0 ||
                pad_bytes + bridge_bytes > max_sh || pad_box[0] < warp) {
                continue;
            }
        }

        std::vector<EditOp> edits;
        std::set<std::string> mutated = {prod_node.name, epi_node->name};
        for (int hop_idx : epilogue_hops) {
            edits.push_back(PlaceInlineOp{hop_idx});
            mutated.insert(ctx.dag.nodes[static_cast<size_t>(hop_idx)].name);
        }

        StageScheduleSpec ost;
        ost.stage_index = 0;
        ost.splits.push_back({oc, "pg_bx", "pg_xi", block_c, TailStrategy::ShiftInwards, false});
        ost.splits.push_back({"pg_xi", "pg_xw", "pg_lane", warp, TailStrategy::ShiftInwards, false});
        ost.splits.push_back({ox, "pg_by", "pg_yi", block_x, TailStrategy::ShiftInwards, false});
        if (cw == sh.warps) {
            ost.reorder_vars = {"pg_yi", "pg_lane", "pg_xw", "pg_bx", "pg_by", oy};
            ost.bindings.push_back({"pg_lane", LoopAnnotation::GPULane, false});
            if (sh.warps > 1) {
                ost.bindings.push_back({"pg_xw", LoopAnnotation::GPUThread, false});
            }
        } else if (cw > sh.warps) {
            ost.splits.push_back({"pg_xw", "pg_xrem", "pg_xw2", sh.warps,
                                  TailStrategy::ShiftInwards, false});
            ost.reorder_vars = {"pg_yi", "pg_xrem", "pg_lane", "pg_xw2", "pg_bx", "pg_by", oy};
            ost.bindings.push_back({"pg_lane", LoopAnnotation::GPULane, false});
            if (sh.warps > 1) {
                ost.bindings.push_back({"pg_xw2", LoopAnnotation::GPUThread, false});
            }
        } else {
            const int yw = sh.warps / cw;
            ost.splits.push_back({"pg_yi", "pg_yrem", "pg_yw", yw, TailStrategy::ShiftInwards, false});
            if (cw > 1) {
                ost.reorder_vars = {"pg_yrem", "pg_lane", "pg_xw", "pg_yw", "pg_bx", "pg_by", oy};
                ost.bindings.push_back({"pg_lane", LoopAnnotation::GPULane, false});
                ost.bindings.push_back({"pg_xw", LoopAnnotation::GPUThread, false});
            } else {
                ost.reorder_vars = {"pg_yrem", "pg_xw", "pg_lane", "pg_yw", "pg_bx", "pg_by", oy};
                ost.bindings.push_back({"pg_lane", LoopAnnotation::GPULane, false});
            }
            ost.bindings.push_back({"pg_yw", LoopAnnotation::GPUThread, false});
        }
        ost.bindings.push_back({"pg_bx", LoopAnnotation::GPUBlock, false});
        ost.bindings.push_back({"pg_by", LoopAnnotation::GPUBlock, false});
        ost.bindings.push_back({oy, LoopAnnotation::GPUBlock, false});

        edits.push_back(SetStagePlanOp{epi_node->topo_index, std::move(ost), warp, sh.warps});
        edits.push_back(SetNeverPartitionOp{epi_node->topo_index, true});

        edits.push_back(PlaceRootOp{prod_node.topo_index});
        auto [pst0, pst1] = synthesize_mma_stages(
            pc, px, upd_sa.rvars[0].var, tn, tm, tk, {py}, extra_rvars, /*unroll_subtiles=*/false);
        edits.push_back(SetStagePlanOp{prod_node.topo_index, std::move(pst0)});
        edits.push_back(SetStagePlanOp{prod_node.topo_index, std::move(pst1)});
        edits.push_back(SetNeverPartitionOp{prod_node.topo_index, true});
        edits.push_back(make_bounds_op(prod_node.topo_index, {}));

        StagingSpec sw;
        sw.kind = StagingKind::SelfWrapRoot;
        sw.consumer_funcs = prod_node.consumers;
        sw.anchor_func = epi_node->name;
        sw.compute_at_var = "pg_bx";
        sw.memory_type = MemoryType::Tile;
        sw.bx = tn;
        sw.by = tm;
        sw.reg_unroll_x = sh.tiles_n;
        sw.reg_unroll_y = sh.tiles_m;
        sw.unroll_outer = sh.warps;
        sw.est_bytes = bridge_bytes;
        edits.push_back(AddStagingOp{prod_node.topo_index, std::move(sw), /*replace_matching=*/true});

        if (pad_node != nullptr) {
            for (const std::string &up_name : pad_node->producers) {
                const FuncNode *up_n = ctx.dag.find_node(up_name);
                if (up_n && up_n->subgraph_id == prod_node.subgraph_id &&
                    up_n->consumers.size() == 1 && can_inline_func(*up_n) &&
                    up_n->stages.size() == 1 &&
                    up_n->stages[0].ops.total_alu_ops() <= ctx.tuning.tactics.gpu_inline_small_alu_ops) {
                    edits.push_back(PlaceInlineOp{up_n->topo_index});
                    mutated.insert(up_n->name);
                }
            }
            edits.push_back(make_compute_at_op(pad_node->topo_index, epi_node->name, "pg_bx",
                                               MemoryType::GPUShared));

            const std::string &pd0 = pad_node->root_bounds[0].var;
            const std::string &pd1 = pad_node->root_bounds[1].var;
            const std::string &pd2 = pad_node->root_bounds[2].var;
            const int pvec = compute_gpu_vector_load_lanes(*pad_node, ctx.target, hw, pad_box[0], warp);
            StageScheduleSpec pad_st;
            pad_st.stage_index = 0;
            if (pvec >= 2) {
                pad_st.splits.push_back({pd0, "pg_po", "pg_pvec", warp * pvec,
                                         TailStrategy::GuardWithIf, false});
                pad_st.splits.push_back({"pg_pvec", "pg_pl", "pg_pv", pvec,
                                         TailStrategy::ShiftInwards, false});
                pad_st.reorder_vars.push_back("pg_pv");
                pad_st.bindings.push_back({"pg_pv", LoopAnnotation::Vectorize, false});
            } else {
                pad_st.splits.push_back({pd0, "pg_po", "pg_pl", warp,
                                         TailStrategy::GuardWithIf, false});
            }
            pad_st.reorder_vars.push_back(pd2);
            if (sh.warps > 1) {
                pad_st.splits.push_back({pd1, "pg_pyo", "pg_pw", sh.warps,
                                         TailStrategy::GuardWithIf, false});
                pad_st.reorder_vars.insert(pad_st.reorder_vars.end(),
                                           {"pg_po", "pg_pyo", "pg_pl", "pg_pw"});
                pad_st.bindings.push_back({"pg_pl", LoopAnnotation::GPULane, false});
                pad_st.bindings.push_back({"pg_pw", LoopAnnotation::GPUThread, false});
            } else {
                pad_st.reorder_vars.insert(pad_st.reorder_vars.end(), {pd1, "pg_po", "pg_pl"});
                pad_st.bindings.push_back({"pg_pl", LoopAnnotation::GPULane, false});
            }
            edits.push_back(SetStagePlanOp{pad_node->topo_index, std::move(pad_st), warp, sh.warps});
            edits.push_back(SetNeverPartitionOp{pad_node->topo_index, true});
            edits.push_back(make_bounds_op(
                pad_node->topo_index,
                make_sliced_extents(*pad_node, pad_box, ctx.tuning.tactics.rvar_slice_max_bound_extent)));
            mutated.insert(pad_node->name);
        }

        cursor.emit(
            "TileReduction:" + unit.id, prod_node, epi_node->subgraph_id,
            compute_unit_delta_ns(ctx, prod_node, unit),
            "mapped 3D contraction onto " + unit.id + " (" + std::to_string(tm) + "x" +
                std::to_string(tn) + "x" + std::to_string(tk) + ", " +
                std::to_string(sh.tiles_n) + "x" + std::to_string(sh.tiles_m) + " tiles/warp, " +
                std::to_string(sh.warps) + " warps) with fused GPUShared epilogue " + epi_node->name,
            std::move(edits), /*clear_compute_with=*/false,
            ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages |
                ScheduleLock::SplitFactors,
            std::move(mutated));
        ++emitted;
    }
}

void decide_matrix_tile_unit(const DecisionCursor &cursor,
                             const MappingWalkState &st,
                             const FuncNode &prod_node,
                             const StageAnalysis &upd_sa,
                             const ComputeUnitSpec &unit) {
    if (prod_node.root_bounds.size() == 3 && st.is_gpu) {
        decide_nd_gpu_matrix_tile(cursor, st, prod_node, upd_sa, unit);
        return;
    }
    const TacticContext &ctx = cursor.ctx;
    const FuncNode *epilogue = find_mma_epilogue_node(ctx.dag, prod_node, unit.tile_n, unit.tile_m);
    const FuncScheduleSpec *epi_spec = epilogue ? cursor.base.find_func(epilogue->name) : nullptr;
    if (!epilogue || !epi_spec || epi_spec->placement != PlacementKind::ComputeRoot ||
        epi_spec->has_lock(ScheduleLock::Stages)) {
        return;
    }
    const int64_t ext_x = epilogue->root_bounds[0].extent_est;
    const int64_t ext_k = upd_sa.rvars[0].extent_est;

    int warps = 1;
    int eff_tile_k = 0;
    int vnni_group = 0;
    const FuncNode *rhs_node = nullptr;
    std::string accum_anchor;
    std::string desc_suffix;

    if (st.is_gpu) {
        if (ext_k < unit.tile_k) {
            return;
        }
        warps = (ext_x >= static_cast<int64_t>(unit.tile_n) * 2) ? 2 : 1;
        eff_tile_k = unit.tile_k;
        if (!epilogue->root_bounds[0].is_constant || !epilogue->root_bounds[1].is_constant ||
            !upd_sa.rvars[0].is_constant || (ext_x % (unit.tile_n * warps)) != 0 ||
            (epilogue->root_bounds[1].extent_est % unit.tile_m) != 0 || (ext_k % eff_tile_k) != 0) {
            return;
        }
        accum_anchor = "pg_xt";
        desc_suffix = ") MemoryType::Tile cooperative matrix unit";
    } else {
        rhs_node = find_amx_rhs_operand(ctx.dag, prod_node);
        if (!rhs_node) {
            return;
        }
        const int elem_bytes = (std::max)(1, widest_output_type(*rhs_node).bytes());
        if (elem_bytes > 2 || (4 % elem_bytes) != 0) {
            return;
        }
        vnni_group = 4 / elem_bytes;
        eff_tile_k = (elem_bytes == 2) ? (std::min)(unit.tile_k, 32) : unit.tile_k;
        if (ext_k < eff_tile_k || (eff_tile_k % vnni_group) != 0 ||
            !epilogue->root_bounds[0].is_constant || !epilogue->root_bounds[1].is_constant ||
            !upd_sa.rvars[0].is_constant || (ext_x % unit.tile_n) != 0 ||
            (epilogue->root_bounds[1].extent_est % unit.tile_m) != 0 || (ext_k % eff_tile_k) != 0) {
            return;
        }
        accum_anchor = "pg_by";
        desc_suffix = ") MemoryType::Tile with VNNI-packed RHS";
    }

    std::vector<EditOp> edits;
    std::set<std::string> mutated{prod_node.name, epilogue->name};
    const std::string &ox = epilogue->root_bounds[0].var;
    const std::string &oy = epilogue->root_bounds[1].var;
    StageScheduleSpec ost;
    ost.stage_index = 0;
    if (st.is_gpu) {
        ost.splits.push_back({ox, "pg_bx", "pg_xi", unit.tile_n * warps, TailStrategy::GuardWithIf, false});
        ost.splits.push_back({"pg_xi", "pg_xt", "pg_mmxi", unit.tile_n, TailStrategy::GuardWithIf, false});
        ost.splits.push_back({oy, "pg_by", "pg_mmyi", unit.tile_m, TailStrategy::GuardWithIf, false});
        ost.reorder_vars = {"pg_mmxi", "pg_mmyi", "pg_xt", "pg_bx", "pg_by"};
        ost.bindings = {{"pg_mmxi", LoopAnnotation::Vectorize, false},
                        {"pg_mmyi", LoopAnnotation::Vectorize, false}};
        if (warps > 1) {
            ost.bindings.push_back({"pg_xt", LoopAnnotation::GPUThread, false});
        }
        ost.bindings.push_back({"pg_bx", LoopAnnotation::GPUBlock, false});
        ost.bindings.push_back({"pg_by", LoopAnnotation::GPUBlock, false});
    } else {
        ost.splits.push_back({ox, "pg_bx", "pg_mmxi", unit.tile_n, TailStrategy::GuardWithIf, false});
        ost.splits.push_back({oy, "pg_by", "pg_mmyi", unit.tile_m, TailStrategy::GuardWithIf, false});
        ost.reorder_vars = {"pg_mmxi", "pg_mmyi", "pg_by", "pg_bx"};
        ost.bindings = {{"pg_mmxi", LoopAnnotation::Vectorize, false},
                        {"pg_mmyi", LoopAnnotation::Vectorize, false}};
        if (ctx.hw_model.caps.supports_cpu_threads &&
            ext_x >= static_cast<int64_t>(unit.tile_n) * 2) {
            ost.bindings.push_back({"pg_bx", LoopAnnotation::Parallel, false});
        }
    }
    edits.push_back(SetStagePlanOp{epilogue->topo_index, std::move(ost)});

    if (rhs_node != nullptr && vnni_group > 0) {
        edits.push_back(make_compute_at_op(rhs_node->topo_index, epilogue->name, "pg_bx"));
        const std::string &bx_var = rhs_node->root_bounds[0].var;
        const std::string &bk_var = rhs_node->root_bounds[1].var;
        StageScheduleSpec bst;
        bst.stage_index = 0;
        bst.splits.push_back({bx_var, "pg_bxo", "pg_bxi", unit.tile_n, TailStrategy::GuardWithIf, false});
        bst.splits.push_back({bk_var, "pg_lko", "pg_lki", vnni_group, TailStrategy::GuardWithIf, false});
        bst.reorder_vars = {"pg_lki", "pg_bxi", "pg_bxo", "pg_lko"};
        bst.bindings = {{"pg_lki", LoopAnnotation::Vectorize, false},
                        {"pg_bxi", LoopAnnotation::Vectorize, false}};
        edits.push_back(SetStagePlanOp{rhs_node->topo_index, std::move(bst)});
        edits.push_back(make_func_dir_op(
            rhs_node->topo_index,
            TargetDirective{TargetDirectiveKind::VNNISplitStorage, bk_var, vnni_group}));
        mutated.insert(rhs_node->name);
    }
    edits.push_back(make_compute_at_op(prod_node.topo_index, epilogue->name, accum_anchor,
                                       MemoryType::Tile));

    auto [pst0, pst1] = synthesize_mma_stages(
        prod_node.root_bounds[0].var, prod_node.root_bounds[1].var,
        upd_sa.rvars[0].var, unit.tile_n, unit.tile_m, eff_tile_k);
    edits.push_back(SetStagePlanOp{prod_node.topo_index, std::move(pst0)});
    edits.push_back(SetStagePlanOp{prod_node.topo_index, std::move(pst1)});

    cursor.emit(
        "TileReduction:" + unit.id, prod_node, epilogue->subgraph_id,
        compute_unit_delta_ns(ctx, prod_node, unit),
        "mapped bilinear contraction to " + unit.id + " (" + std::to_string(unit.tile_m) + "x" +
            std::to_string(unit.tile_n) + "x" + std::to_string(eff_tile_k) + desc_suffix,
        std::move(edits), /*clear_compute_with=*/false,
        ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
        std::move(mutated));
}

void emit_cpu_coupled_rvar_cone_blocking(const DecisionCursor &cursor,
                                         const MappingWalkState &st,
                                         const FuncNode &node,
                                         const FuncNode &epi_node,
                                         const FuncScheduleSpec &ps_synth,
                                         const CpuMicroTileShape &mt,
                                         const CPUCandidateConfig &ecfg,
                                         const std::string &xo_var,
                                         const std::vector<int64_t> &pbox,
                                         double base_delta,
                                         std::vector<EditOp> coupled_edits,
                                         std::set<std::string> coupled_mut) {
    if (ps_synth.stages.size() < 2) {
        return;
    }
    const TacticContext &ctx = cursor.ctx;
    const std::string rvar_outer =
        find_serial_rvar_loop(node, ctx.trace, ps_synth.stages[1], /*from_outer=*/true);
    if (rvar_outer.empty()) {
        return;
    }
    const auto rfp = compute_loop_footprint(node, ctx.trace, ps_synth.stages[1], rvar_outer);
    if (!rfp.has_value()) {
        return;
    }
    std::vector<int64_t> c_rbox = rfp->pure_box;
    for (size_t d = 0; d < pbox.size() && d < c_rbox.size(); ++d) {
        if (pbox[d] >= 1) {
            c_rbox[d] = (std::min)(c_rbox[d], pbox[d]);
        }
    }

    uint64_t used_stack = 0;
    bool any_coupled = false;
    constexpr uint32_t kFullLock = ScheduleLock::Placement | ScheduleLock::Stages |
                                   ScheduleLock::SplitFactors | ScheduleLock::Storage;

    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (ef.consumer_stage < 1 || !ef.binds_rvar_to_pure_dim) {
            continue;
        }
        const FuncNode *rn = ctx.dag.find_node(ef.producer_name);
        if (!rn || rn->is_output || is_extern_func(*rn) || rn->is_wrapper || rn->consumers.size() != 1) {
            continue;
        }
        const bool is_real_compute =
            (rn->stages.size() >= 2) || (!rn->stages.empty() && rn->stages[0].ops.total_alu_ops() > 0);
        const FuncScheduleSpec *rs = cursor.base.find_func(rn->name);
        if (!is_real_compute || !rs || rs->placement == PlacementKind::ComputeInline ||
            rs->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        const std::vector<int64_t> rbox =
            compute_exact_producer_box_extents(ctx.dag, *rn, node, c_rbox, &rfp->rvar_slices);
        const uint64_t rbytes = compute_box_bytes(*rn, rbox);
        if (rbytes == 0 || used_stack + rbytes > st.stack_budget) {
            continue;
        }

        coupled_edits.push_back(make_compute_at_op(
            rn->topo_index, node.name, rvar_outer, MemoryType::Stack, false, false, false,
            FusionDepth::OuterTileComputeAt, {}, kFullLock));
        coupled_edits.push_back(make_bounds_op(
            rn->topo_index,
            make_sliced_extents(*rn, rbox, ctx.tuning.tactics.rvar_slice_max_bound_extent)));

        FuncScheduleSpec r_scratch = *rs;
        r_scratch.placement = PlacementKind::ComputeAt;
        r_scratch.compute_at_func = node.name;
        r_scratch.compute_at_var = rvar_outer;
        r_scratch.memory_type = MemoryType::Stack;
        bind_sliced_extents(r_scratch, *rn, rbox, ctx.tuning.tactics.rvar_slice_max_bound_extent);
        CPUCandidateConfig rcfg = ecfg;
        rcfg.rvar_chunk = 0;
        apply_stage_schedules(r_scratch, *rn, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                              rcfg, GPUCandidateConfig{}, ctx.tuning.grammar, &rbox);
        append_stage_plan_ops(rn->topo_index, r_scratch, coupled_edits, kFullLock);

        used_stack += rbytes;
        coupled_mut.insert(rn->name);
        any_coupled = true;

        for (const std::string &up_name : rn->producers) {
            const FuncNode *up_n = ctx.dag.find_node(up_name);
            if (!up_n || up_n->is_output || is_extern_func(*up_n) ||
                (up_n->is_wrapper && up_n->producers.empty()) || up_n->consumers.size() != 1) {
                continue;
            }
            const int64_t up_area = max_outgoing_stencil_span(ctx.dag, *up_n, 0) *
                                    max_outgoing_stencil_span(ctx.dag, *up_n, 1) *
                                    max_outgoing_stencil_span(ctx.dag, *up_n, 2);
            if (up_area < ctx.tuning.tactics.multi_consumer_stencil_min_area &&
                !up_n->has_boundary_clamp_select) {
                continue;
            }
            const std::vector<int64_t> up_box =
                compute_exact_producer_box_extents(ctx.dag, *up_n, *rn, rbox);
            const uint64_t up_bytes = compute_box_bytes(*up_n, up_box);
            if (up_bytes == 0 || used_stack + up_bytes > st.stack_budget) {
                continue;
            }
            coupled_edits.push_back(make_compute_at_op(
                up_n->topo_index, node.name, rvar_outer, MemoryType::Stack, false, true, false,
                FusionDepth::OuterTileComputeAt, up_box));
            used_stack += up_bytes;
            coupled_mut.insert(up_name);
        }
    }
    if (any_coupled) {
        cursor.emit(
            "TileReduction:AccumulatorBlocking", node, epi_node.subgraph_id,
            base_delta + tier_staging_delta_ns(ctx, used_stack, 3.0),
            "fused " + std::to_string(mt.uc) + "x" + std::to_string(mt.ux) + "x" +
                std::to_string(mt.uy) + " register-blocked contraction into " + epi_node.name +
                "." + xo_var + " with coupled RVar producer cone at " + node.name + "." + rvar_outer,
            std::move(coupled_edits), /*clear_compute_with=*/false, kFullLock,
            std::move(coupled_mut));
    }
}

void emit_cpu_epilogue_coupled_blocking(const DecisionCursor &cursor,
                                        const MappingWalkState &st,
                                        const FuncNode &node,
                                        const FuncScheduleSpec &orig,
                                        const FuncNode &epi_node,
                                        const std::vector<int> &epilogue_hops,
                                        const CpuMicroTileShape &mt,
                                        const CPUCandidateConfig &ccfg,
                                        const std::vector<std::string> &reuse_order,
                                        double base_delta) {
    const TacticContext &ctx = cursor.ctx;
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const GrammarConfig &gtune = ctx.tuning.grammar;
    const FuncScheduleSpec *es_orig = cursor.base.find_func(epi_node.name);
    if (!es_orig) {
        return;
    }

    FuncScheduleSpec es_scratch = *es_orig;
    CPUCandidateConfig ecfg = ccfg;
    ecfg.lattice_level = FusionDepth::InnerSubtileComputeAt;
    apply_stage_schedules(es_scratch, epi_node, ctx.trace, ctx.target, hw, ecfg,
                          GPUCandidateConfig{}, gtune);
    std::string xo_var;
    if (!es_scratch.stages.empty()) {
        const SimulatedStage esim = simulate_stage_loops(epi_node, ctx.trace, es_scratch.stages[0]);
        for (const SimulatedLoop &sl : esim.inner_to_outer) {
            if (!esim.valid || sl.annotation == LoopAnnotation::Parallel) {
                break;
            }
            if (xo_var.empty() && sl.annotation == LoopAnnotation::Serial &&
                (sl.var.find(kVecTileOuterPrefix) == 0 ||
                 sl.var.find(kChannelTileOuterPrefix) == 0)) {
                xo_var = sl.var;
            }
        }
    }
    if (xo_var.empty() || !nothing_anchored_to(cursor.base, node.name)) {
        return;
    }

    const auto xfp = compute_loop_footprint(epi_node, ctx.trace, es_scratch.stages[0], xo_var);
    std::vector<int64_t> pbox;
    if (xfp.has_value()) {
        pbox = compute_exact_producer_box_extents(ctx.dag, node, epi_node, xfp->pure_box);
    }

    FuncScheduleSpec ps_scratch = orig;
    ps_scratch.placement = PlacementKind::ComputeAt;
    ps_scratch.compute_at_func = epi_node.name;
    ps_scratch.compute_at_var = xo_var;
    ps_scratch.memory_type = MemoryType::Stack;
    apply_stage_schedules(ps_scratch, node, ctx.trace, ctx.target, hw, ecfg, GPUCandidateConfig{},
                          gtune, pbox.empty() ? nullptr : &pbox);

    constexpr uint32_t kEpiLock =
        ScheduleLock::Placement | ScheduleLock::Stages | ScheduleLock::SplitFactors;
    constexpr uint32_t kProdLock = kEpiLock | ScheduleLock::Storage;

    std::vector<EditOp> edits;
    std::set<std::string> epi_mutated = {node.name, epi_node.name};
    for (int hop_idx : epilogue_hops) {
        edits.push_back(PlaceInlineOp{hop_idx});
        epi_mutated.insert(ctx.dag.nodes[static_cast<size_t>(hop_idx)].name);
    }
    append_stage_plan_ops(epi_node.topo_index, es_scratch, edits, kEpiLock);
    edits.push_back(make_compute_at_op(node.topo_index, epi_node.name, xo_var, MemoryType::Stack,
                                       false, false, false, FusionDepth::OuterTileComputeAt, {},
                                       kProdLock));
    append_stage_plan_ops(node.topo_index, ps_scratch, edits, kProdLock);
    if (!reuse_order.empty()) {
        edits.push_back(make_storage_order_op(node.topo_index, reuse_order));
    }

    const double fused_delta = base_delta + materialization_delta_ns(ctx, node.estimated_root_bytes);
    cursor.emit("TileReduction:AccumulatorBlocking", node, epi_node.subgraph_id, fused_delta,
                "fused " + std::to_string(mt.uc) + "x" + std::to_string(mt.ux) + "x" +
                    std::to_string(mt.uy) + " register-blocked contraction into " +
                    epi_node.name + "." + xo_var,
                edits, /*clear_compute_with=*/false, kProdLock, epi_mutated);

    // Optional L1D/Stack weight-panel packing at `epi_node.par_var`.
    const int nat_v = (std::max)(2, natural_vector_lanes(node, hw));
    const int64_t tile_c = static_cast<int64_t>(mt.uc) * static_cast<int64_t>(nat_v);
    const bool exact_c_div =
        !node.root_bounds.empty() && tile_c > 0 && (node.root_bounds[0].extent_est % tile_c) == 0;
    if (exact_c_div && !es_scratch.stages.empty() && ps_scratch.stages.size() >= 2) {
        const SimulatedStage es_sim = simulate_stage_loops(epi_node, ctx.trace, es_scratch.stages[0]);
        const std::string par_var = find_simulated_loop(es_sim, LoopAnnotation::Parallel, false);
        for (const std::string &in_name : node.producers) {
            const FuncNode *wn = ctx.dag.find_node(in_name);
            if (!wn || !wn->is_wrapper || !wn->producers.empty() ||
                wn->root_bounds.size() < 3 || node.root_bounds.empty() ||
                wn->root_bounds[0].extent_est != node.root_bounds[0].extent_est) {
                continue;
            }
            bool read_s0 = false;
            bool read_s1 = false;
            for (const EdgeFootprint &ef : node.incoming_edges) {
                if (ef.producer_name == in_name) {
                    read_s0 |= (ef.consumer_stage == 0);
                    read_s1 |= (ef.consumer_stage == 1);
                }
            }
            if (!read_s1 || read_s0 || par_var.empty()) {
                continue;
            }
            const auto pfp = compute_loop_footprint(epi_node, ctx.trace, es_scratch.stages[0], par_var);
            if (!pfp.has_value()) {
                break;
            }
            const std::vector<int64_t> nbox =
                compute_exact_producer_box_extents(ctx.dag, node, epi_node, pfp->pure_box);
            const std::vector<int64_t> wbox =
                compute_exact_producer_box_extents(ctx.dag, *wn, node, nbox);
            const uint64_t w_bytes = compute_box_bytes(*wn, wbox);
            const int64_t spatial_pts =
                (nbox.size() >= 3 ? nbox[1] * nbox[2] : (nbox.size() >= 2 ? nbox[1] : 1));
            const int64_t micro_pts = static_cast<int64_t>(mt.ux) * static_cast<int64_t>(mt.uy);
            if (w_bytes > 0 && w_bytes <= st.stack_budget && spatial_pts > micro_pts) {
                StagingSpec vn;
                vn.kind = StagingKind::WrapEdge;
                vn.consumer_funcs = {node.name};
                vn.anchor_func = epi_node.name;
                vn.compute_at_var = par_var;
                vn.memory_type = MemoryType::Stack;
                vn.vec_lanes = (std::max)(2, natural_vector_lanes(*wn, hw));
                vn.est_bytes = w_bytes;
                std::vector<EditOp> pack_edits = edits;
                pack_edits.push_back(AddStagingOp{wn->topo_index, std::move(vn)});
                std::set<std::string> pack_mut = epi_mutated;
                pack_mut.insert(wn->name);
                cursor.emit(
                    "TileReduction:WeightPanelPack", node, epi_node.subgraph_id,
                    fused_delta + tier_staging_delta_ns(ctx, w_bytes, 4.0),
                    "packed " + wn->name + " into contiguous L1D panel at " + epi_node.name + "." +
                        par_var + " (" + std::to_string(w_bytes) + " B)",
                    std::move(pack_edits), /*clear_compute_with=*/false, kProdLock,
                    std::move(pack_mut));
            }
            break;
        }
    }

    emit_cpu_coupled_rvar_cone_blocking(cursor, st, node, epi_node, ps_scratch, mt, ecfg, xo_var,
                                        pbox, fused_delta, std::move(edits), std::move(epi_mutated));
}

void decide_accumulator_blocking(const DecisionCursor &cursor,
                                 const MappingWalkState &st,
                                 const FuncNode &node,
                                 const FuncScheduleSpec &orig) {
    const TacticContext &ctx = cursor.ctx;
    if (node.stages.size() < 2 || node.root_bounds.size() < 2 ||
        orig.placement != PlacementKind::ComputeRoot || orig.memory_type == MemoryType::Tile ||
        orig.has_lock(ScheduleLock::Stages) || orig.has_lock(ScheduleLock::SplitFactors) ||
        has_upstream_attached_producers(cursor.base, node.name)) {
        return;
    }
    const int min_rvar = (std::max)(2, ctx.tuning.tactics.contraction_min_rvar_extent);
    const bool qualifies = any_stage(node, [&](const StageAnalysis &sa) {
        if (!sa.algebra.contraction.has_value() || sa.rvars.empty()) {
            return false;
        }
        int64_t total_rv = 1;
        for (const auto &rv : sa.rvars) {
            total_rv *= (std::max<int64_t>)(1, rv.extent_est);
            if (total_rv >= min_rvar) {
                return true;
            }
        }
        return false;
    });
    if (!qualifies) {
        return;
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const GrammarConfig &gtune = ctx.tuning.grammar;
    if (!st.is_gpu) {
        const int nat_v = (std::max)(2, natural_vector_lanes(node, hw));
        const bool channel_first =
            (node.preferred_reuse_lane_dim == 0 ||
             (node.preferred_reuse_lane_dim < 0 && node.root_bounds.size() >= 3 &&
              node.root_bounds[0].extent_est >= nat_v && node.root_bounds[0].extent_est <= 128 &&
              node.root_bounds[1].extent_est >= 16 && node.root_bounds[2].extent_est >= 16));
        if ((node.preferred_reuse_lane_dim < 0 && !channel_first) || !gtune.enable_reuse_matrix_axis) {
            return;
        }
        const int64_t ext_c = !node.root_bounds.empty() ? node.root_bounds[0].extent_est : 0;
        const int64_t ext_x = node.root_bounds.size() >= 2 ? node.root_bounds[1].extent_est : 0;
        const int64_t ext_y = node.root_bounds.size() >= 3 ? node.root_bounds[2].extent_est : 0;
        const auto shapes = synthesize_cpu_register_micro_tiles(
            ctx.hw_model, gtune, ctx.tuning.tactics.accumulator_blocking_max_cpu_shapes,
            ext_x, ext_y, ext_c, nat_v);
        const std::vector<std::string> pargs = get_pure_storage_args(node);
        std::vector<std::string> reuse_order;
        if (node.preferred_reuse_lane_dim > 0 &&
            static_cast<size_t>(node.preferred_reuse_lane_dim) < pargs.size()) {
            reuse_order.push_back(pargs[static_cast<size_t>(node.preferred_reuse_lane_dim)]);
            for (size_t d = 0; d < pargs.size(); ++d) {
                if (static_cast<int>(d) != node.preferred_reuse_lane_dim) {
                    reuse_order.push_back(pargs[d]);
                }
            }
        }
        std::vector<int> epilogue_hops;
        const FuncNode *epi_node = find_contraction_epilogue_root(
            ctx.dag, cursor.base, node, ctx.tuning.func_graph.max_contraction_epilogue_hops,
            &epilogue_hops);

        for (size_t mt_idx = 0; mt_idx < shapes.size(); ++mt_idx) {
            const CpuMicroTileShape &mt = shapes[mt_idx];
            const double reuse = static_cast<double>((std::max)(2, mt.uc * mt.ux * mt.uy));
            const double delta = -stage_est_ns(ctx, node) * std::clamp(1.0 - 1.0 / reuse, 0.15, 0.70);

            CPUCandidateConfig ccfg;
            ccfg.lattice_level = FusionDepth::OuterTileComputeAt;
            ccfg.unroll_c = mt.uc;
            ccfg.unroll_x = mt.ux;
            ccfg.unroll_y = mt.uy;
            ccfg.prefer_reuse_axis = true;
            ccfg.fuse_outer_parallel = true;
            ccfg.rvar_chunk = (std::max)(nat_v * mt.uc, gtune.rvar_stage_chunk_size);

            if (epi_node != nullptr && !orig.has_lock(ScheduleLock::Placement)) {
                emit_cpu_epilogue_coupled_blocking(cursor, st, node, orig, *epi_node, epilogue_hops,
                                                   mt, ccfg, reuse_order, delta);
            }
            if (epi_node == nullptr || mt_idx == 0) {
                std::vector<EditOp> edits =
                    synthesize_stage_plan_edits(ctx, node, orig, ccfg, GPUCandidateConfig{});
                if (!reuse_order.empty()) {
                    edits.push_back(make_storage_order_op(node.topo_index, reuse_order));
                }
                cursor.emit(
                    "TileReduction:AccumulatorBlocking", node, node.subgraph_id, delta,
                    "blocked contraction accumulators into " + std::to_string(mt.uc) + "x" +
                        std::to_string(mt.ux) + "x" + std::to_string(mt.uy) +
                        " register micro-tile from SIMD register capacity",
                    std::move(edits), /*clear_compute_with=*/false,
                    ScheduleLock::Stages | ScheduleLock::SplitFactors | ScheduleLock::Storage,
                    {node.name});
            }
        }
        return;
    }

    const int warp = (std::max)(16, ctx.hw_model.caps.warp_width);
    const int max_rdim = (std::max)(2, gtune.max_register_tile_dim);
    const int reg_cap = max_live_ssa_unroll(
        node, 1, hw, /*is_gpu=*/true, gtune.register_accum_utilization_cap);
    const auto shapes = synthesize_gpu_register_tiles(
        max_rdim, (std::max)(4, reg_cap * 2), ctx.tuning.tactics.accumulator_blocking_max_gpu_shapes);
    const int bx = (std::min)(warp, 16);
    const int by = (std::max)(4, (std::min)(8, ctx.hw_model.caps.max_gpu_workgroup_threads / bx));
    for (const GpuRegisterTileShape &rt : shapes) {
        GPUCandidateConfig gcfg;
        gcfg.bx = bx;
        gcfg.by = by;
        gcfg.coarsen_x = rt.cx;
        gcfg.coarsen_y = rt.cy;
        gcfg.lattice_level = FusionDepth::OuterTileComputeAt;
        gcfg.stage_rvar_in_shared = true;
        gcfg.rvar_chunk = gtune.rvar_stage_chunk_size;
        std::vector<EditOp> edits =
            synthesize_stage_plan_edits(ctx, node, orig, CPUCandidateConfig{}, gcfg);
        const double reuse = static_cast<double>((std::max)(2, rt.cx * rt.cy));
        cursor.emit(
            "TileReduction:AccumulatorBlocking", node, node.subgraph_id,
            -stage_est_ns(ctx, node) * std::clamp(1.0 - 1.0 / reuse, 0.15, 0.70),
            "blocked GPU contraction into " + std::to_string(rt.cx) + "x" + std::to_string(rt.cy) +
                " per-thread register accumulators",
            std::move(edits), /*clear_compute_with=*/false,
            ScheduleLock::Stages | ScheduleLock::SplitFactors, {node.name});
    }
}

void decide_rvar_chunking(const DecisionCursor &cursor,
                          const FuncNode &node,
                          const FuncScheduleSpec &orig,
                          const StageAnalysis &sa) {
    const TacticContext &ctx = cursor.ctx;
    const int chunk = ctx.tuning.grammar.rvar_stage_chunk_size;
    if (chunk < 4 || orig.placement != PlacementKind::ComputeRoot ||
        orig.has_lock(ScheduleLock::Stages) || orig.has_lock(ScheduleLock::SplitFactors) ||
        sa.rvars.empty() || sa.rvars[0].extent_est < 32) {
        return;
    }
    const StageScheduleSpec *orig_st = find_stage_spec(orig, sa.stage_index);
    if (orig_st != nullptr) {
        if (orig_st->rfactor.enabled) {
            return;
        }
        for (const SplitDirective &sp : orig_st->splits) {
            if (sp.is_rvar && sp.old_var == sa.rvars[0].var) {
                return;
            }
        }
    }
    CPUCandidateConfig ccfg;
    ccfg.rvar_chunk = chunk;
    GPUCandidateConfig gcfg;
    gcfg.rvar_chunk = chunk;
    std::vector<EditOp> edits = synthesize_rdom_update_edits(ctx, node, orig, ccfg, gcfg);
    if (!edits.empty()) {
        cursor.emit("TileReduction:RVarChunking", node, node.subgraph_id,
                    -0.12 * stage_est_ns(ctx, node),
                    "chunked reduction axis " + sa.rvars[0].var + " into " +
                        std::to_string(chunk) + "-step blocks for local operand reuse",
                    std::move(edits), /*clear_compute_with=*/false,
                    ScheduleLock::Stages | ScheduleLock::SplitFactors, {node.name});
    }
}

void append_gpu_contraction_shared_operand_edits(const TacticContext &ctx,
                                                 const ScheduleTree &base_tree,
                                                 const FuncNode &node,
                                                 const FuncScheduleSpec &ps_synth,
                                                 const std::vector<int64_t> &pbox,
                                                 int eff_bx,
                                                 int eff_by,
                                                 uint64_t shared_budget,
                                                 std::vector<EditOp> &edits,
                                                 std::set<std::string> &mutated) {
    if (ps_synth.stages.size() < 2) {
        return;
    }
    const std::string rvar_loop =
        find_serial_rvar_loop(node, ctx.trace, ps_synth.stages[1], /*from_outer=*/true);
    if (rvar_loop.empty()) {
        return;
    }
    const auto rfp = compute_loop_footprint(node, ctx.trace, ps_synth.stages[1], rvar_loop);
    if (!rfp.has_value()) {
        return;
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const GrammarConfig &gtune = ctx.tuning.grammar;
    uint64_t sh_used = 0;
    struct PendingWrap {
        int idx;
        StagingSpec spec;
    };
    std::vector<PendingWrap> wraps;

    for (const std::string &in_name : node.producers) {
        const FuncNode *in_node = ctx.dag.find_node(in_name);
        if (!in_node) {
            continue;
        }
        const FuncScheduleSpec *in_spec = base_tree.find_func(in_name);
        const bool is_raw_input = (in_node->is_wrapper && in_node->producers.empty());
        const bool is_external_root =
            (!is_raw_input && in_node->subgraph_id != node.subgraph_id &&
             in_spec != nullptr && in_spec->placement == PlacementKind::ComputeRoot);
        if (!is_raw_input && !is_external_root) {
            continue;
        }
        bool read_in_s0 = false;
        bool read_in_s1 = false;
        for (const EdgeFootprint &ef : node.incoming_edges) {
            if (ef.producer_name == in_name) {
                read_in_s0 |= (ef.consumer_stage == 0);
                read_in_s1 |= (ef.consumer_stage == 1);
            }
        }
        if (!read_in_s1 || read_in_s0) {
            continue;
        }
        const std::vector<int64_t> ibox =
            compute_exact_producer_box_extents(ctx.dag, *in_node, node, pbox, &rfp->rvar_slices);
        const uint64_t ibytes = compute_box_bytes(*in_node, ibox);
        if (ibytes == 0 || sh_used + ibytes > shared_budget) {
            continue;
        }
        StagingSpec vn;
        vn.kind = StagingKind::WrapEdge;
        vn.consumer_funcs = {node.name};
        vn.anchor_func = node.name;
        vn.compute_at_var = rvar_loop;
        vn.memory_type = MemoryType::GPUShared;
        adapt_gpu_shared_in_threads(*in_node, ctx.target, hw, !ibox.empty() ? ibox[0] : 1,
                                    eff_bx, eff_by, vn.bx, vn.by, vn.vec_lanes);
        vn.align_modulus = compute_coprime_stride_modulus(
            *in_node, ibox, /*is_gpu_shared=*/true, vn.vec_lanes, hw, gtune);
        vn.est_bytes = ibytes;
        sh_used += ibytes;
        mutated.insert(in_node->name);
        wraps.push_back(PendingWrap{in_node->topo_index, std::move(vn)});
    }

    if (wraps.size() >= 2) {
        std::sort(wraps.begin(), wraps.end(),
                  [](const PendingWrap &a, const PendingWrap &b) { return a.idx < b.idx; });
        const FuncNode &n0 = ctx.dag.nodes[static_cast<size_t>(wraps[0].idx)];
        const FuncNode &n1 = ctx.dag.nodes[static_cast<size_t>(wraps[1].idx)];
        if (wraps[0].spec.bx == wraps[1].spec.bx && wraps[0].spec.by == wraps[1].spec.by &&
            ((wraps[0].spec.vec_lanes >= 2) == (wraps[1].spec.vec_lanes >= 2)) &&
            n0.root_bounds.size() >= 2 && n0.root_bounds.size() == n1.root_bounds.size() &&
            !has_staging(base_tree.funcs[static_cast<size_t>(wraps[0].idx)], StagingKind::WrapEdge) &&
            !has_staging(base_tree.funcs[static_cast<size_t>(wraps[1].idx)], StagingKind::WrapEdge)) {
            wraps[1].spec.compute_with_peer_func = n0.name;
        }
    }
    for (PendingWrap &pw : wraps) {
        edits.push_back(AddStagingOp{pw.idx, std::move(pw.spec)});
    }

    for (const std::string &in_name : node.producers) {
        const FuncNode *in_node = ctx.dag.find_node(in_name);
        if (!in_node || in_node->is_output || is_extern_func(*in_node) ||
            (in_node->is_wrapper && in_node->producers.empty()) || in_node->consumers.size() != 1 ||
            in_node->subgraph_id != node.subgraph_id) {
            continue;
        }
        const FuncScheduleSpec *in_spec = base_tree.find_func(in_name);
        const bool stageable =
            in_spec != nullptr &&
            (in_spec->placement == PlacementKind::ComputeRoot ||
             (in_spec->placement == PlacementKind::ComputeInline && in_node->has_boundary_clamp_select));
        if (!stageable || in_spec->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        const bool binds_rvar = std::any_of(
            node.incoming_edges.begin(), node.incoming_edges.end(), [&](const EdgeFootprint &ef) {
                return ef.producer_name == in_name && ef.consumer_stage == 1 && ef.binds_rvar_to_pure_dim;
            });
        if (!binds_rvar) {
            continue;
        }
        const std::vector<int64_t> ibox =
            compute_exact_producer_box_extents(ctx.dag, *in_node, node, pbox, &rfp->rvar_slices);
        const uint64_t ibytes = compute_box_bytes(*in_node, ibox);
        if (ibytes == 0 || sh_used + ibytes > shared_budget ||
            !nothing_anchored_to(base_tree, in_node->name)) {
            continue;
        }
        edits.push_back(make_compute_at_op(
            in_node->topo_index, node.name, rvar_loop, MemoryType::GPUShared, false, false, true,
            FusionDepth::OuterTileComputeAt, ibox));
        edits.push_back(make_bounds_op(
            in_node->topo_index,
            make_sliced_extents(*in_node, ibox, ctx.tuning.tactics.rvar_slice_max_bound_extent)));
        sh_used += ibytes;
        mutated.insert(in_name);
    }
}

void try_emit_block_register_config(const DecisionCursor &cursor,
                                    const MappingWalkState &st,
                                    const FuncNode &node,
                                    const FuncScheduleSpec &orig,
                                    const FuncNode &cnode,
                                    const FuncScheduleSpec &cs_orig,
                                    const std::vector<int> &epilogue_hops,
                                    const std::vector<std::string> &p_args,
                                    uint64_t thread_reg_cap,
                                    int bx,
                                    int by,
                                    int cx,
                                    int cy,
                                    bool prefer_reuse,
                                    int rchunk_override) {
    const TacticContext &ctx = cursor.ctx;
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const GrammarConfig &gtune = ctx.tuning.grammar;

    GPUCandidateConfig gcfg;
    gcfg.bx = bx;
    gcfg.by = by;
    gcfg.coarsen_x = cx;
    gcfg.coarsen_y = cy;
    gcfg.prefer_reuse_axis = prefer_reuse;
    gcfg.stage_rvar_in_shared = true;
    gcfg.rvar_chunk = rchunk_override > 0 ? rchunk_override : gtune.rvar_stage_chunk_size;
    gcfg.lattice_level = FusionDepth::OuterTileComputeAt;

    FuncScheduleSpec cs_scratch = cs_orig;
    apply_stage_schedules(cs_scratch, cnode, ctx.trace, ctx.target, hw, CPUCandidateConfig{}, gcfg, gtune);
    if (cs_scratch.stages.empty()) {
        return;
    }
    const SimulatedStage csim = simulate_stage_loops(cnode, ctx.trace, cs_scratch.stages[0]);
    const std::string block_var = find_simulated_loop(csim, LoopAnnotation::GPUBlock, false);
    if (block_var.empty()) {
        return;
    }
    const auto bfp = compute_loop_footprint(cnode, ctx.trace, cs_scratch.stages[0], block_var);
    if (!bfp.has_value()) {
        return;
    }
    const std::vector<int64_t> pbox =
        compute_exact_producer_box_extents(ctx.dag, node, cnode, bfp->pure_box);
    if (pbox.size() != p_args.size()) {
        return;
    }
    for (size_t d = 0; d < cnode.root_bounds.size(); ++d) {
        const bool require_const = cnode.is_output;
        if (pbox[d] > 1 && ((require_const && !cnode.root_bounds[d].is_constant) ||
                            cnode.root_bounds[d].extent_est < pbox[d] ||
                            (cnode.root_bounds[d].extent_est % pbox[d]) != 0)) {
            return;
        }
    }
    for (SplitDirective &sp : cs_scratch.stages[0].splits) {
        if (!sp.is_rvar && sp.tail == TailStrategy::GuardWithIf) {
            sp.tail = TailStrategy::ShiftInwards;
        }
    }
    const auto [eff_bx, eff_by] = extract_effective_gpu_threads(cs_scratch, gcfg);
    const uint64_t n_thr = static_cast<uint64_t>((std::max)(1, eff_bx)) *
                           static_cast<uint64_t>((std::max)(1, eff_by));
    if (!prefer_reuse && ((pbox[0] % (std::max)(1, eff_bx)) != 0 ||
                          (pbox[1] % (std::max)(1, eff_by)) != 0)) {
        return;
    }
    const uint64_t pbox_bytes = compute_box_bytes(node, pbox);
    if (pbox_bytes == 0 || (pbox_bytes / n_thr) > thread_reg_cap ||
        !nothing_anchored_to(cursor.base, node.name)) {
        return;
    }

    FuncScheduleSpec ps_scratch = orig;
    ps_scratch.placement = PlacementKind::ComputeAt;
    ps_scratch.compute_at_func = cnode.name;
    ps_scratch.compute_at_var = block_var;
    ps_scratch.memory_type = MemoryType::Register;
    ps_scratch.bound_extents.clear();
    for (size_t d = 0; d < p_args.size(); ++d) {
        ps_scratch.bound_extents.push_back(
            BoundExtentSpec{p_args[d], static_cast<int>((std::max<int64_t>)(1, pbox[d]))});
    }
    GPUCandidateConfig eff_gcfg = gcfg;
    eff_gcfg.bx = eff_bx;
    eff_gcfg.by = eff_by;
    if (!prefer_reuse && eff_bx > 0 && eff_by > 0) {
        eff_gcfg.coarsen_x = static_cast<int>((std::max<int64_t>)(1, pbox[0] / eff_bx));
        eff_gcfg.coarsen_y = static_cast<int>((std::max<int64_t>)(1, pbox[1] / eff_by));
    }
    apply_stage_schedules(ps_scratch, node, ctx.trace, ctx.target, hw, CPUCandidateConfig{},
                          eff_gcfg, gtune, &pbox);

    std::vector<EditOp> base_edits;
    std::set<std::string> base_mut = {node.name, cnode.name};
    for (int hop_idx : epilogue_hops) {
        base_edits.push_back(PlaceInlineOp{hop_idx});
        base_mut.insert(ctx.dag.nodes[static_cast<size_t>(hop_idx)].name);
    }
    append_stage_plan_ops(cnode.topo_index, cs_scratch, base_edits);
    base_edits.push_back(make_compute_at_op(node.topo_index, cnode.name, block_var,
                                            MemoryType::Register));
    base_edits.push_back(make_bounds_op(node.topo_index, ps_scratch.bound_extents));
    append_stage_plan_ops(node.topo_index, ps_scratch, base_edits);

    const double reuse = static_cast<double>((std::max)(2, cx * cy));
    const double delta =
        materialization_delta_ns(ctx, node.estimated_root_bytes) -
        stage_est_ns(ctx, node) * std::clamp(1.0 - 1.0 / reuse, 0.20, 0.75);

    {
        std::vector<EditOp> direct_edits = base_edits;
        std::set<std::string> direct_mut = base_mut;
        for (const std::string &in_name : node.producers) {
            const FuncNode *in_node = ctx.dag.find_node(in_name);
            if (!in_node || in_node->subgraph_id != node.subgraph_id ||
                in_node->consumers.size() != 1 || in_node->stages.size() != 1 ||
                !can_inline_func(*in_node) ||
                (!in_node->has_boundary_clamp_select &&
                 in_node->stages[0].ops.total_alu_ops() > ctx.tuning.tactics.gpu_inline_small_alu_ops)) {
                continue;
            }
            for (const std::string &up_name : in_node->producers) {
                const FuncNode *up_n = ctx.dag.find_node(up_name);
                if (up_n && up_n->subgraph_id == node.subgraph_id &&
                    up_n->consumers.size() == 1 && can_inline_func(*up_n) &&
                    up_n->stages.size() == 1 &&
                    up_n->stages[0].ops.total_alu_ops() <= ctx.tuning.tactics.gpu_inline_small_alu_ops) {
                    direct_edits.push_back(PlaceInlineOp{up_n->topo_index});
                    direct_mut.insert(up_n->name);
                }
            }
            direct_edits.push_back(PlaceInlineOp{in_node->topo_index});
            direct_mut.insert(in_node->name);
        }
        cursor.emit(
            "TileReduction:BlockRegisterDirect", node, node.subgraph_id, delta,
            "promoted GPU contraction accumulator to block-level MemoryType::Register (" +
                std::to_string(eff_bx) + "x" + std::to_string(eff_by) + " threads, " +
                std::to_string(cx) + "x" + std::to_string(cy) +
                " register tile, direct cache loads)",
            std::move(direct_edits), /*clear_compute_with=*/false,
            ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
            std::move(direct_mut));
    }

    append_gpu_contraction_shared_operand_edits(
        ctx, cursor.base, node, ps_scratch, pbox, eff_bx, eff_by, st.shared_budget,
        base_edits, base_mut);
    cursor.emit(
        "TileReduction:BlockRegisterAccumulator", node, node.subgraph_id, delta * 1.15,
        "promoted GPU contraction accumulator to block-level MemoryType::Register (" +
            std::to_string(eff_bx) + "x" + std::to_string(eff_by) + " threads, " +
            std::to_string(cx) + "x" + std::to_string(cy) +
            " register tile) with cooperative GPUShared operand staging",
        std::move(base_edits), /*clear_compute_with=*/false,
        ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
        std::move(base_mut));
}

void decide_block_register_accumulator(const DecisionCursor &cursor,
                                       const MappingWalkState &st,
                                       const FuncNode &node,
                                       const FuncScheduleSpec &orig) {
    const TacticContext &ctx = cursor.ctx;
    if (!st.is_gpu || node.is_output || node.stages.size() < 2 || node.consumers.size() != 1 ||
        node.root_bounds.size() < 2 || orig.memory_type == MemoryType::Register ||
        orig.memory_type == MemoryType::Tile || orig.has_lock(ScheduleLock::Placement) ||
        orig.has_lock(ScheduleLock::Storage) || orig.has_lock(ScheduleLock::Stages) ||
        !is_spatially_thread_private(ctx.dag, node)) {
        return;
    }
    std::vector<int> epilogue_hops;
    const FuncNode *cnode = find_contraction_epilogue_root(
        ctx.dag, cursor.base, node, ctx.tuning.func_graph.max_contraction_epilogue_hops,
        &epilogue_hops);
    const FuncScheduleSpec *cs_orig = cnode ? cursor.base.find_func(cnode->name) : nullptr;
    if (!cnode || !cs_orig ||
        (cnode->is_output &&
         (!cnode->root_bounds[0].is_constant || !cnode->root_bounds[1].is_constant))) {
        return;
    }
    const std::vector<std::string> p_args = get_pure_storage_args(node);
    if (p_args.size() != node.root_bounds.size()) {
        return;
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const GrammarConfig &gtune = ctx.tuning.grammar;
    const int warp = (std::max)(16, ctx.hw_model.caps.warp_width);
    const uint64_t thread_reg_cap = static_cast<uint64_t>((std::max)(16, gtune.gpu_thread_local_max_bytes));
    const int max_rdim = (std::max)(2, gtune.max_register_tile_dim);
    const int reg_cap = max_live_ssa_unroll(
        node, 1, hw, /*is_gpu=*/true, gtune.register_accum_utilization_cap);
    const int elem_bytes = (std::max)(1, node.bytes_per_point);
    const int reg_budget_acc = static_cast<int>(thread_reg_cap / static_cast<uint64_t>(elem_bytes));
    const auto shapes = synthesize_gpu_register_tiles(
        max_rdim, (std::max)(4, (std::max)(reg_cap * 2, reg_budget_acc)), /*max_results=*/4);

    if (node.root_bounds.size() >= 3 && node.preferred_reuse_lane_dim >= 0 &&
        gtune.enable_reuse_matrix_axis) {
        for (const auto &[by_v, cx_v, cy_v] :
             std::vector<std::tuple<int, int, int>>{{8, 2, 2}, {8, 4, 2}, {4, 2, 2}, {4, 2, 1}}) {
            try_emit_block_register_config(cursor, st, node, orig, *cnode, *cs_orig, epilogue_hops,
                                           p_args, thread_reg_cap, warp, by_v, cx_v, cy_v, true, 0);
        }
    }
    const int bx = (std::min)(warp, 16);
    const int by = (std::max)(4, (std::min)(8, ctx.hw_model.caps.max_gpu_workgroup_threads / bx));
    const int base_rchunk = (std::max)(4, gtune.rvar_stage_chunk_size);
    for (const GpuRegisterTileShape &rt : shapes) {
        try_emit_block_register_config(cursor, st, node, orig, *cnode, *cs_orig, epilogue_hops,
                                       p_args, thread_reg_cap, bx, by, rt.cx, rt.cy, false, base_rchunk);
        if (rt.cx * rt.cy >= 16 && rt.cx * rt.cy <= 32) {
            try_emit_block_register_config(cursor, st, node, orig, *cnode, *cs_orig, epilogue_hops,
                                           p_args, thread_reg_cap, bx, by, rt.cx, rt.cy, false,
                                           base_rchunk * 2);
        }
    }
}

void decide_reg_chunked_col_reduction(const DecisionCursor &cursor,
                                      const MappingWalkState &st,
                                      const FuncNode &node,
                                      const FuncScheduleSpec &orig,
                                      const StageAnalysis &sa) {
    const TacticContext &ctx = cursor.ctx;
    if (st.is_gpu || node.stages.size() != 2 || sa.stage_index != 1 || sa.pure_dims.empty() ||
        sa.rvars.empty() || sa.has_sequential_self_dep || sa.has_scatter_store ||
        sa.preferred_stride1_dim != 0 || orig.placement != PlacementKind::ComputeRoot ||
        orig.memory_type == MemoryType::Tile || orig.has_lock(ScheduleLock::Stages) ||
        orig.has_lock(ScheduleLock::SplitFactors)) {
        return;
    }
    const StageScheduleSpec *orig_st1 = find_stage_spec(orig, 1);
    if (orig_st1 != nullptr && (orig_st1->rfactor.enabled || orig_st1->use_atomic)) {
        return;
    }
    const AssocCheckInfo assoc = check_update_associativity(node, 1);
    if (!assoc.associative) {
        return;
    }

    // Verify `x` (pure dim 0) is orthogonal to every RVar across incoming update reads.
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (ef.consumer_stage != 1 || ef.relation.dims.empty()) {
            continue;
        }
        if (ef.relation.dims[0].depends_on_rvar) {
            return;
        }
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int v_lanes = (std::max)(2, natural_vector_lanes(node, hw));
    const int64_t ext_x = sa.pure_dims[0].extent_est;
    if (ext_x < static_cast<int64_t>(v_lanes) * 4) {
        return;
    }

    const int num_vec_regs = (std::max)(8, hw.simd.num_vector_registers);
    int u_acc = std::clamp(num_vec_regs / 4, 2, 4);
    int64_t other_non_unit_pts = 1;
    std::vector<std::string> non_unit_pure;
    std::vector<std::string> unit_pure;
    for (size_t d = 1; d < sa.pure_dims.size(); ++d) {
        if (sa.pure_dims[d].extent_est > 1) {
            non_unit_pure.push_back(sa.pure_dims[d].var);
            other_non_unit_pts =
                saturating_mul_i64(other_non_unit_pts, sa.pure_dims[d].extent_est);
        } else {
            unit_pure.push_back(sa.pure_dims[d].var);
        }
    }
    // If `ext_x == v_lanes * u_acc` and there are no outer non-unit pure dims, halve `u_acc` to 2
    // so `xo_par` retains >= 2 parallel chunks when threads are available.
    if (other_non_unit_pts == 1 && ext_x <= static_cast<int64_t>(v_lanes) * u_acc && u_acc > 2) {
        u_acc = 2;
    }
    const int reg_chunk = v_lanes * u_acc;
    if (ext_x < reg_chunk) {
        return;
    }

    const std::string &x_var = sa.pure_dims[0].var;
    const int64_t xo_trips = (ext_x + reg_chunk - 1) / reg_chunk;
    const int64_t total_par_trips = saturating_mul_i64(xo_trips, other_non_unit_pts);
    int64_t rvar_pts = 1;
    for (const DimBound &rv : sa.rvars) {
        rvar_pts = saturating_mul_i64(rvar_pts, (std::max<int64_t>)(1, rv.extent_est));
    }
    const int64_t tot_upd_ops = saturating_mul_i64(
        saturating_mul_i64((std::max<int64_t>)(1, node.estimated_root_points), rvar_pts),
        (std::max<int64_t>)(1, sa.ops.total_alu_ops() + sa.ops.loads));
    const bool enable_par =
        ctx.hw_model.caps.supports_cpu_threads && total_par_trips >= 2 &&
        (tot_upd_ops >= ctx.tuning.grammar.min_parallel_work_ops ||
         ctx.hw_model.costs.parallel_payoff_positive(
             (std::max)(2, hw.core_topology.effective_threads()), tot_upd_ops,
             saturating_mul_i64(node.estimated_root_bytes, (std::min<int64_t>)(rvar_pts, 16))));

    // Stage 1: `split(x, xo_par, x_mid, reg_chunk)` + `split(x_mid, xo_reg, xi_vec, V)`,
    // `[xi_vec (Vectorize), xo_reg (Unroll), ry... (Serial), xo_par, ...outer pure dims...]`.
    StageScheduleSpec ust;
    ust.stage_index = 1;
    ust.splits.push_back(
        {x_var, "pg_rc_xo_par", "pg_rc_x_mid", reg_chunk, TailStrategy::GuardWithIf, false});
    ust.splits.push_back(
        {"pg_rc_x_mid", "pg_rc_xo_reg", "pg_rc_xi_vec", v_lanes, TailStrategy::GuardWithIf, false});
    ust.reorder_vars = {"pg_rc_xi_vec", "pg_rc_xo_reg"};
    for (const DimBound &rv : sa.rvars) {
        ust.reorder_vars.push_back(rv.var);
    }

    std::vector<std::string> u_par_sources;
    if (xo_trips > 1 || non_unit_pure.empty()) {
        u_par_sources.push_back("pg_rc_xo_par");
    }
    for (const std::string &pv : non_unit_pure) {
        u_par_sources.push_back(pv);
    }
    for (const std::string &pv : u_par_sources) {
        ust.reorder_vars.push_back(pv);
    }
    if (xo_trips <= 1 && !non_unit_pure.empty()) {
        ust.reorder_vars.push_back("pg_rc_xo_par");
    }
    for (const std::string &uv : unit_pure) {
        ust.reorder_vars.push_back(uv);
    }

    std::string u_par_var = u_par_sources.front();
    for (size_t k = 1; k < u_par_sources.size(); ++k) {
        const std::string fn =
            (k + 1 == u_par_sources.size()) ? "pg_rc_par" : ("pg_rc_p" + std::to_string(k));
        ust.fuses.push_back({u_par_var, u_par_sources[k], fn});
        u_par_var = fn;
    }
    ust.bindings.push_back({"pg_rc_xi_vec", LoopAnnotation::Vectorize, false});
    ust.bindings.push_back({"pg_rc_xo_reg", LoopAnnotation::Unroll, false});
    if (enable_par) {
        ust.bindings.push_back({u_par_var, LoopAnnotation::Parallel, false});
    }

    // Stage 0: vectorize `x` and parallelize matching outer strips.
    StageScheduleSpec pst;
    pst.stage_index = 0;
    pst.splits.push_back(
        {x_var, "pg_rc0_xo_par", "pg_rc0_x_mid", reg_chunk, TailStrategy::GuardWithIf, false});
    pst.splits.push_back(
        {"pg_rc0_x_mid", "pg_rc0_xo_reg", "pg_rc0_xi_vec", v_lanes, TailStrategy::GuardWithIf, false});
    pst.reorder_vars = {"pg_rc0_xi_vec", "pg_rc0_xo_reg"};

    std::vector<std::string> p0_par_sources;
    if (xo_trips > 1 || non_unit_pure.empty()) {
        p0_par_sources.push_back("pg_rc0_xo_par");
    }
    for (const std::string &pv : non_unit_pure) {
        p0_par_sources.push_back(pv);
    }
    for (const std::string &pv : p0_par_sources) {
        pst.reorder_vars.push_back(pv);
    }
    if (xo_trips <= 1 && !non_unit_pure.empty()) {
        pst.reorder_vars.push_back("pg_rc0_xo_par");
    }
    for (const std::string &uv : unit_pure) {
        pst.reorder_vars.push_back(uv);
    }

    std::string p0_par_var = p0_par_sources.front();
    for (size_t k = 1; k < p0_par_sources.size(); ++k) {
        const std::string fn =
            (k + 1 == p0_par_sources.size()) ? "pg_rc0_par" : ("pg_rc0_p" + std::to_string(k));
        pst.fuses.push_back({p0_par_var, p0_par_sources[k], fn});
        p0_par_var = fn;
    }
    pst.bindings.push_back({"pg_rc0_xi_vec", LoopAnnotation::Vectorize, false});
    pst.bindings.push_back({"pg_rc0_xo_reg", LoopAnnotation::Unroll, false});
    const int64_t st0_ops = saturating_mul_i64(
        (std::max<int64_t>)(1, node.estimated_root_points),
        (std::max<int64_t>)(1, node.stages[0].ops.total_alu_ops() + 1));
    if (enable_par &&
        (st0_ops >= ctx.tuning.grammar.min_parallel_work_ops ||
         node.estimated_root_bytes >= 65536 ||
         ctx.hw_model.costs.parallel_payoff_positive(
             (std::max)(2, hw.core_topology.effective_threads()), st0_ops,
             node.estimated_root_bytes))) {
        pst.bindings.push_back({p0_par_var, LoopAnnotation::Parallel, false});
    }

    const double delta = -0.22 * stage_est_ns(ctx, node);
    cursor.emit(
        "TileReduction:RegChunkedCol", node, node.subgraph_id, delta,
        "2-level register-chunked orthogonal column reduction on " + x_var + " (" +
            std::to_string(u_acc) + "x" + std::to_string(v_lanes) + "=" +
            std::to_string(reg_chunk) + " SIMD accumulators across " + sa.rvars[0].var + ")",
        {SetStagePlanOp{node.topo_index, std::move(pst), reg_chunk, 1, u_acc},
         SetStagePlanOp{node.topo_index, std::move(ust), reg_chunk, 1, u_acc}},
        /*clear_compute_with=*/true,
        ScheduleLock::Stages | ScheduleLock::SplitFactors, {node.name});
}

void decide_starved_rfactor_stage(const DecisionCursor &cursor,
                                  const MappingWalkState &st,
                                  const FuncNode &node,
                                  const FuncScheduleSpec &orig,
                                  const StageAnalysis &sa) {
    const TacticContext &ctx = cursor.ctx;
    if (orig.placement != PlacementKind::ComputeRoot || orig.has_lock(ScheduleLock::Stages) ||
        orig.has_lock(ScheduleLock::SplitFactors) || sa.rvars.empty() ||
        sa.has_sequential_self_dep) {
        return;
    }
    const StageScheduleSpec *orig_st = find_stage_spec(orig, sa.stage_index);
    const bool already_factored_or_atomic =
        (orig_st != nullptr && (orig_st->rfactor.enabled || orig_st->use_atomic));
    const bool can_try_unified_split =
        st.is_gpu && ctx.hw_model.raw_profile.gpu.unified_memory &&
        !has_staging(orig, StagingKind::FactorReduction);
    if (already_factored_or_atomic && !can_try_unified_split) {
        return;
    }
    size_t best_ri = sa.rvars.size();
    int64_t best_ext = 0;
    for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
        const bool assoc = ri < sa.rvar_is_associative.size() && sa.rvar_is_associative[ri];
        if (assoc && sa.rvars[ri].extent_est > best_ext) {
            best_ext = sa.rvars[ri].extent_est;
            best_ri = ri;
        }
    }
    if (best_ri >= sa.rvars.size() || best_ext < 16) {
        return;
    }

    // Check small constant channel dim (`2..4`) on CPU (`HWC` row reductions where unrolling `c`
    // leaves `pure_parallelism_est / c < target_par`).
    int hwc_chan_idx = -1;
    int64_t hwc_chan_ext = 1;
    if (!st.is_gpu) {
        for (size_t d = 0; d < sa.pure_dims.size(); ++d) {
            if (sa.pure_dims[d].is_constant && sa.pure_dims[d].extent_est >= 2 &&
                sa.pure_dims[d].extent_est <= 4) {
                hwc_chan_idx = static_cast<int>(d);
                hwc_chan_ext = sa.pure_dims[d].extent_est;
                break;
            }
        }
    }
    const int64_t eff_non_chan_par = (std::max<int64_t>)(1, sa.pure_parallelism_est / hwc_chan_ext);
    if (sa.pure_parallelism_est >= st.target_par &&
        (hwc_chan_idx < 0 || eff_non_chan_par >= st.target_par)) {
        return;
    }

    const int natural_v = natural_vector_lanes(node, ctx.hw_model.raw_profile);
    const std::string &rv_name = sa.rvars[best_ri].var;

    if (sa.pure_parallelism_est < st.target_par) {
        if (!already_factored_or_atomic) {
            const std::vector<int> splits = synthesize_rfactor_splits(
                best_ext, (std::max<int64_t>)(1, sa.pure_parallelism_est), st.target_par, natural_v);
            int emitted = 0;
            for (int f : splits) {
                if (f < 2 || emitted >= 2) {
                    break;
                }
                const double delta = parallelism_delta_ns(
                    ctx, node, sa.pure_parallelism_est, sa.pure_parallelism_est * f);
                propose_rfactor_func(
                    cursor.out, "ParallelizeReduction:RFactor", node, sa.stage_index, rv_name, f,
                    /*vectorize_intermediate=*/!st.is_gpu, delta,
                    "factored associative reduction over " + rv_name + " by " + std::to_string(f) +
                        "x (.rfactor) to expose parallelism (" + std::to_string(sa.pure_parallelism_est) +
                        " pure pts < " + std::to_string(st.target_par) + " target workers)");
                ++emitted;
            }
        }

        // Unified-Memory GPU Split `rfactor`: run `intm` as a single GPU kernel and combine the
        // `warp_width` partials on the host CPU without a second GPU kernel launch!
        if (can_try_unified_split &&
            node.stages.size() == 2 && sa.stage_index == 1 &&
            check_update_associativity(node, sa.stage_index).associative) {
            const int warp_w = std::clamp(ctx.hw_model.caps.warp_width, 4, 64);
            const int rf_factor =
                (best_ext >= warp_w) ? warp_w : (std::max)(2, static_cast<int>(best_ext / 2));
            const int64_t pure_pts = (std::max<int64_t>)(1, sa.pure_parallelism_est);
            const int64_t combine_pts = saturating_mul_i64(pure_pts, rf_factor);
            const int64_t combine_bytes =
                saturating_mul_i64(combine_pts, (std::max)(1, node.bytes_per_point));
            if (rf_factor >= 2 &&
                !ctx.hw_model.costs.parallel_payoff_positive(2, combine_pts, combine_bytes)) {
                const int cpu_v = (std::max)(2, natural_v);
                StageScheduleSpec host_st0;
                host_st0.stage_index = 0;
                if (!node.stages[0].pure_dims.empty()) {
                    const DimBound &d0 = node.stages[0].pure_dims[0];
                    if (d0.extent_est >= cpu_v) {
                        host_st0.splits.push_back(
                            {d0.var, "pg_srf_xo", "pg_srf_xi", cpu_v, TailStrategy::GuardWithIf, false});
                        host_st0.reorder_vars = {"pg_srf_xi", "pg_srf_xo"};
                        host_st0.bindings.push_back({"pg_srf_xi", LoopAnnotation::Vectorize, false});
                    } else {
                        host_st0.reorder_vars = {d0.var};
                    }
                    for (size_t d = 1; d < node.stages[0].pure_dims.size(); ++d) {
                        host_st0.reorder_vars.push_back(node.stages[0].pure_dims[d].var);
                    }
                }

                StageScheduleSpec host_st1;
                host_st1.stage_index = sa.stage_index;
                if (!sa.pure_dims.empty() && sa.pure_dims[0].extent_est >= cpu_v) {
                    host_st1.splits.push_back({sa.pure_dims[0].var, "pg_srf_uxo", "pg_srf_uxi",
                                               cpu_v, TailStrategy::GuardWithIf, false});
                    host_st1.bindings.push_back({"pg_srf_uxi", LoopAnnotation::Vectorize, false});
                }

                StagingSpec rf_vn;
                rf_vn.kind = StagingKind::FactorReduction;
                rf_vn.stage_index = sa.stage_index;
                rf_vn.bx = rf_factor;
                rf_vn.by = 1;
                rf_vn.est_bytes = static_cast<uint64_t>((std::max<int64_t>)(0, combine_bytes));

                const double split_delta =
                    parallelism_delta_ns(ctx, node, sa.pure_parallelism_est,
                                         saturating_mul_i64(pure_pts, rf_factor)) -
                    ctx.hw_model.costs.launch_or_barrier_ns;
                cursor.emit(
                    "ParallelizeReduction:SplitRFactorHost", node, node.subgraph_id, split_delta,
                    "split unified-memory GPU reduction over " + rv_name + " into single " +
                        std::to_string(rf_factor) + "-lane GPU rfactor kernel + host-CPU combine",
                    {SetStagePlanOp{node.topo_index, std::move(host_st0)},
                     SetStagePlanOp{node.topo_index, std::move(host_st1)},
                     SetRFactorOp{node.topo_index, sa.stage_index, rv_name, rf_factor,
                                  /*vectorize_intermediate=*/false},
                     AddStagingOp{node.topo_index, std::move(rf_vn)}},
                    /*clear_compute_with=*/true,
                    ScheduleLock::Stages | ScheduleLock::SplitFactors, {node.name});
            }
        }
    }

    // CPU `HWC` Row `rfactor`: keep small constant channel dim (`2..4`) unrolled on `node`'s
    // update stage while factoring starved `rx` across parallel lanes.
    if (!st.is_gpu && hwc_chan_idx >= 0 && eff_non_chan_par < st.target_par &&
        check_update_associativity(node, sa.stage_index).associative) {
        const std::vector<int> hwc_splits =
            synthesize_rfactor_splits(best_ext, eff_non_chan_par, st.target_par, natural_v);
        if (!hwc_splits.empty() && hwc_splits[0] >= 2) {
            const int f_hwc = hwc_splits[0];
            const std::string &c_var = sa.pure_dims[static_cast<size_t>(hwc_chan_idx)].var;
            const double hwc_delta =
                parallelism_delta_ns(ctx, node, eff_non_chan_par, eff_non_chan_par * f_hwc);
            cursor.emit(
                "ParallelizeReduction:RFactor", node, node.subgraph_id, hwc_delta * 1.05,
                "factored HWC row reduction over " + rv_name + " by " + std::to_string(f_hwc) +
                    "x (.rfactor) with channel " + c_var + " unrolled",
                {SetRFactorOp{node.topo_index, sa.stage_index, rv_name, f_hwc,
                              /*vectorize_intermediate=*/false},
                 SetLoopBindingsOp{node.topo_index, sa.stage_index, {{c_var, LoopAnnotation::Unroll, /*is_rvar=*/false}}}},
                /*clear_compute_with=*/true,
                ScheduleLock::Stages | ScheduleLock::SplitFactors, {node.name});
        }
    }
}

void decide_atomic_stage(const DecisionCursor &cursor,
                         const MappingWalkState &st,
                         const FuncNode &node,
                         const FuncScheduleSpec &orig,
                         const StageAnalysis &sa) {
    const TacticContext &ctx = cursor.ctx;
    if (orig.placement != PlacementKind::ComputeRoot || orig.memory_type == MemoryType::Tile ||
        orig.has_lock(ScheduleLock::Stages) || orig.has_lock(ScheduleLock::SplitFactors) ||
        sa.rvars.empty() || sa.has_sequential_self_dep ||
        (!st.is_gpu && sa.pure_parallelism_est >= st.target_par) ||
        (st.is_gpu && !sa.has_scatter_store && sa.pure_parallelism_est >= st.target_par) ||
        !ctx.hw_model.caps.supports_atomic(widest_output_type(node))) {
        return;
    }
    const StageScheduleSpec *orig_st = find_stage_spec(orig, sa.stage_index);
    if (orig_st != nullptr && (orig_st->use_atomic || orig_st->rfactor.enabled)) {
        return;
    }
    const AssocCheckInfo assoc = check_update_associativity(node, sa.stage_index);
    if (!assoc.associative || !assoc.commutative || assoc.lhs_self_referential) {
        return;
    }
    CPUCandidateConfig ccfg;
    ccfg.rdom_strategy = RDomStrategy::AtomicParallel;
    GPUCandidateConfig gcfg;
    gcfg.rdom_strategy = RDomStrategy::AtomicParallel;
    std::vector<EditOp> edits =
        synthesize_rdom_update_edits(ctx, node, orig, ccfg, gcfg, sa.stage_index);
    if (!edits.empty()) {
        cursor.emit(
            "ParallelizeReduction:Atomic", node, node.subgraph_id,
            parallelism_delta_ns(ctx, node, sa.pure_parallelism_est, st.target_par),
            "parallelized associative update stage " + std::to_string(sa.stage_index) +
                " with hardware atomics over " + sa.rvars[0].var,
            std::move(edits), /*clear_compute_with=*/false, ScheduleLock::Stages, {node.name});
    }
}

// -----------------------------------------------------------------------------
// Branch 4: `Scatter` Privatization & Warp-Lane Scatter
// -----------------------------------------------------------------------------

void decide_scatter_privatization(const DecisionCursor &cursor,
                                  const MappingWalkState &st,
                                  const FuncNode &node,
                                  const FuncScheduleSpec &spec) {
    const TacticContext &ctx = cursor.ctx;
    if (node.is_output || spec.placement != PlacementKind::ComputeRoot ||
        spec.has_lock(ScheduleLock::Placement) || spec.stages.empty() ||
        has_staging(spec, StagingKind::SelfWrapRoot) ||
        (st.is_gpu && node.root_bounds.size() > 2)) {
        return;
    }
    const SimulatedStage sim = simulate_stage_loops(node, ctx.trace, spec.stages[0]);
    if (!sim.valid || sim.inner_to_outer.empty()) {
        return;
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
        return;
    }
    const MemoryType mem = st.is_gpu ? MemoryType::GPUShared : MemoryType::Stack;
    const int vlanes = natural_vector_lanes(node, ctx.hw_model.raw_profile);
    const double delta = parallelism_delta_ns(ctx, node, 1, st.target_par);

    propose_self_wrapper_func(
        cursor.out, "ParallelizeReduction:ScatterPrivatization", node, outer_var, mem, vlanes, delta,
        "privatized scatter updates per " + outer_var + " in " +
            (st.is_gpu ? std::string("GPUShared") : std::string("Stack")) + " via SelfWrapRoot");

    const StageScheduleSpec *st1 = find_stage_spec(spec, 1);
    if (st.is_gpu || st1 == nullptr || node.root_bounds.size() < 2) {
        return;
    }
    std::string row_var;
    const SimulatedStage usim = simulate_stage_loops(node, ctx.trace, *st1);
    if (usim.valid) {
        for (int k = static_cast<int>(usim.inner_to_outer.size()) - 1; k >= 0; --k) {
            if (!usim.inner_to_outer[static_cast<size_t>(k)].is_rvar) {
                row_var = usim.inner_to_outer[static_cast<size_t>(k)].var;
                break;
            }
        }
    }
    if (row_var.empty()) {
        return;
    }

    StagingSpec sw;
    sw.kind = StagingKind::SelfWrapRoot;
    sw.consumer_funcs = node.consumers;
    sw.compute_at_var = outer_var;
    sw.memory_type = mem;
    sw.vec_lanes = (std::max)(1, vlanes);
    std::vector<EditOp> edits{AddStagingOp{node.topo_index, std::move(sw)}};
    std::set<std::string> mutated = {node.name};
    bool any_cone = false;

    for (const std::string &pname : node.producers) {
        const FuncNode *pnode = ctx.dag.find_node(pname);
        const FuncScheduleSpec *pspec = pnode ? cursor.base.find_func(pname) : nullptr;
        if (!pnode || !pspec || pnode->is_output || is_extern_func(*pnode) ||
            num_func_stages(*pnode) != 1 || pnode->consumers.size() < 2 ||
            pspec->placement != PlacementKind::ComputeRoot ||
            pspec->has_lock(ScheduleLock::Placement) ||
            has_staging(*pspec, StagingKind::SplitCone) ||
            total_node_alu_ops(*pnode) > ctx.tuning.grammar.max_inlined_ast_ops) {
            continue;
        }
        const auto ufp = compute_loop_footprint(node, ctx.trace, *st1, row_var);
        if (!ufp.has_value()) {
            continue;
        }
        const std::vector<int64_t> pbox =
            compute_exact_producer_box_extents(ctx.dag, *pnode, node, ufp->pure_box);
        const uint64_t pbytes = compute_box_bytes(*pnode, pbox);
        if (pbytes == 0 || pbytes > st.stack_budget ||
            !nothing_anchored_to(cursor.base, pnode->name)) {
            continue;
        }
        const int p_vl = (std::max)(8, natural_vector_lanes(*pnode, ctx.hw_model.raw_profile));
        edits.push_back(AddStagingOp{
            pnode->topo_index,
            make_split_cone_spec({node.name}, node.name, row_var, {}, MemoryType::Stack, p_vl,
                                 /*hoist_storage=*/false, pbytes)});
        edits.push_back(PlaceInlineOp{pnode->topo_index});
        mutated.insert(pnode->name);
        any_cone = true;
    }
    if (any_cone) {
        cursor.emit(
            "ParallelizeReduction:ScatterPrivatization", node, node.subgraph_id,
            delta + materialization_delta_ns(ctx, node.estimated_root_bytes, 0.5),
            "privatized scatter updates in Stack via SelfWrapRoot with per-row Stack SplitCone producer clone",
            std::move(edits), /*clear_compute_with=*/false,
            ScheduleLock::Placement | ScheduleLock::Storage, std::move(mutated));
    }
}

void decide_warp_lane_scatter_stage(const DecisionCursor &cursor,
                                    const MappingWalkState &st,
                                    const FuncNode &node,
                                    const FuncScheduleSpec &orig,
                                    const StageAnalysis &sa) {
    const TacticContext &ctx = cursor.ctx;
    const int warp = ctx.hw_model.caps.warp_width;
    if (!st.is_gpu || !ctx.hw_model.caps.supports_gpu_lanes || warp < 16 ||
        node.root_bounds.size() > 2 || orig.placement != PlacementKind::ComputeRoot ||
        orig.memory_type == MemoryType::Tile || orig.has_lock(ScheduleLock::Stages) ||
        orig.has_lock(ScheduleLock::SplitFactors) || sa.rvars.empty() ||
        sa.has_sequential_self_dep ||
        !ctx.hw_model.caps.supports_atomic(widest_output_type(node))) {
        return;
    }
    int64_t total_bins = 1;
    for (const DimBound &db : node.root_bounds) {
        total_bins *= (std::max<int64_t>)(1, db.extent_est);
    }
    if (total_bins > 1024) {
        return;
    }
    const AssocCheckInfo assoc = check_update_associativity(node, sa.stage_index);
    if (!assoc.associative || !assoc.commutative || assoc.lhs_self_referential) {
        return;
    }
    size_t best_ri = sa.rvars.size();
    int64_t best_ext = 0;
    for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
        if (sa.rvars[ri].extent_est > best_ext) {
            best_ext = sa.rvars[ri].extent_est;
            best_ri = ri;
        }
    }
    if (best_ri >= sa.rvars.size() || best_ext < static_cast<int64_t>(warp) * 4) {
        return;
    }

    StageScheduleSpec ust;
    ust.stage_index = sa.stage_index;
    ust.use_atomic = true;
    const std::string &rv = sa.rvars[best_ri].var;
    ust.splits.push_back({rv, "pg_wl_ro", "pg_wl_ri", warp, TailStrategy::GuardWithIf, true});
    ust.bindings.push_back({"pg_wl_ri", LoopAnnotation::GPULane, true});
    ust.bindings.push_back({"pg_wl_ro", LoopAnnotation::GPUBlock, true});
    ust.reorder_vars = {"pg_wl_ri"};
    for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
        if (ri != best_ri) {
            ust.reorder_vars.push_back(sa.rvars[ri].var);
        }
    }
    ust.reorder_vars.push_back("pg_wl_ro");
    for (const DimBound &db : sa.pure_dims) {
        ust.reorder_vars.push_back(db.var);
    }
    propose_stage_loops_func(
        cursor.out, "ParallelizeReduction:WarpLaneScatter", node, std::move(ust),
        parallelism_delta_ns(ctx, node, sa.pure_parallelism_est, best_ext),
        "mapped compact scatter update stage " + std::to_string(sa.stage_index) + " onto " +
            std::to_string(warp) + "-wide warp-lane atomics over " + rv,
        ScheduleLock::Stages | ScheduleLock::SplitFactors);
}

void decide_injective_scatter_stage(const DecisionCursor &cursor,
                                    const MappingWalkState &st,
                                    const FuncNode &node,
                                    const FuncScheduleSpec &orig,
                                    const StageAnalysis &sa) {
    const TacticContext &ctx = cursor.ctx;
    if (orig.placement != PlacementKind::ComputeRoot || orig.memory_type == MemoryType::Tile ||
        orig.has_lock(ScheduleLock::Stages) || orig.has_lock(ScheduleLock::SplitFactors) ||
        sa.rvars.empty() || sa.has_sequential_self_dep || !sa.algebra.scatter.has_value() ||
        sa.algebra.scatter->injective_rvar_mask == 0) {
        return;
    }
    const StageScheduleSpec *orig_st = find_stage_spec(orig, sa.stage_index);
    if (orig_st != nullptr && (orig_st->allow_race_conditions || orig_st->rfactor.enabled)) {
        return;
    }

    const uint32_t inj_mask = sa.algebra.scatter->injective_rvar_mask;
    const AssocCheckInfo assoc = check_update_associativity(node, sa.stage_index);
    const bool can_reorder_rvars = (assoc.associative && assoc.commutative);

    std::vector<size_t> serial_outer_rvars;
    for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
        const bool bit_set = (ri < 32) && ((inj_mask & (uint32_t{1} << ri)) != 0);
        if (!bit_set) {
            serial_outer_rvars.push_back(ri);
        }
    }
    // When `!can_reorder_rvars`, Halide's `Stage::reorder` requires `rvar_ordinal` to remain
    // non-decreasing from inner to outer, so any RVar with ordinal above the first non-injective
    // RVar must also remain in the outer serial nest.
    const size_t outer_cutoff =
        (!can_reorder_rvars && !serial_outer_rvars.empty()) ? serial_outer_rvars.front() : sa.rvars.size();

    std::vector<size_t> inj_pool;
    std::vector<size_t> active_inj;
    for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
        if (ri >= outer_cutoff) {
            if (std::find(serial_outer_rvars.begin(), serial_outer_rvars.end(), ri) ==
                serial_outer_rvars.end()) {
                serial_outer_rvars.push_back(ri);
            }
            continue;
        }
        if ((ri < 32) && ((inj_mask & (uint32_t{1} << ri)) != 0)) {
            inj_pool.push_back(ri);
            if (sa.rvars[ri].extent_est >= 4) {
                active_inj.push_back(ri);
            }
        }
    }
    std::sort(serial_outer_rvars.begin(), serial_outer_rvars.end());
    if (active_inj.empty()) {
        return;
    }
    const bool has_serial_outer_rvar = !serial_outer_rvars.empty();

    if (st.is_gpu) {
        // Halide forbids `GPUBlock` loops nested inside an outer `Serial` `piece` RVar; only emit
        // GPU `GPUBlock + GPUThread` when all RVars are injective (`!has_serial_outer_rvar`).
        if (has_serial_outer_rvar || sa.rvars.size() > 3) {
            return;
        }
        StageScheduleSpec ust;
        ust.stage_index = sa.stage_index;
        ust.allow_race_conditions = true;
        for (const DimBound &pd : sa.pure_dims) {
            ust.reorder_vars.push_back(pd.var);
        }

        const int warp = std::clamp(ctx.hw_model.caps.warp_width, 8, 64);
        int64_t par_gain_pts = 1;
        for (size_t ri : active_inj) {
            par_gain_pts = saturating_mul_i64(par_gain_pts, sa.rvars[ri].extent_est);
        }

        if (active_inj.size() >= 2 && can_reorder_rvars) {
            const size_t rx_i = active_inj[0];
            const size_t ry_i = active_inj[1];
            const int bx = (std::min)(16, static_cast<int>((std::max<int64_t>)(4, sa.rvars[rx_i].extent_est)));
            const int by = (std::min)(8, static_cast<int>((std::max<int64_t>)(4, sa.rvars[ry_i].extent_est)));
            ust.splits.push_back(
                {sa.rvars[rx_i].var, "pg_is_bx", "pg_is_tx", bx, TailStrategy::GuardWithIf, true});
            ust.splits.push_back(
                {sa.rvars[ry_i].var, "pg_is_by", "pg_is_ty", by, TailStrategy::GuardWithIf, true});
            ust.reorder_vars.push_back("pg_is_tx");
            ust.reorder_vars.push_back("pg_is_ty");
            ust.reorder_vars.push_back("pg_is_bx");
            ust.reorder_vars.push_back("pg_is_by");
            ust.bindings.push_back({"pg_is_tx", LoopAnnotation::GPUThread, true});
            ust.bindings.push_back({"pg_is_ty", LoopAnnotation::GPUThread, true});
            ust.bindings.push_back({"pg_is_bx", LoopAnnotation::GPUBlock, true});
            ust.bindings.push_back({"pg_is_by", LoopAnnotation::GPUBlock, true});
            for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
                if (ri != rx_i && ri != ry_i) {
                    ust.reorder_vars.push_back(sa.rvars[ri].var);
                    ust.bindings.push_back({sa.rvars[ri].var, LoopAnnotation::GPUBlock, true});
                }
            }
        } else {
            // Non-decreasing `rvar_ordinal` order (`[tx, bx, ry, rz]`), legal even when
            // `!(assoc.associative && assoc.commutative)` (direct overwrite scatters/compaction).
            const size_t rx_i = active_inj.front();
            const int bx = (std::min)(warp, static_cast<int>((std::max<int64_t>)(4, sa.rvars[rx_i].extent_est)));
            for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
                if (ri == rx_i) {
                    ust.splits.push_back({sa.rvars[ri].var, "pg_is_bx", "pg_is_tx", bx,
                                          TailStrategy::GuardWithIf, true});
                    ust.reorder_vars.push_back("pg_is_tx");
                    ust.reorder_vars.push_back("pg_is_bx");
                    ust.bindings.push_back({"pg_is_tx", LoopAnnotation::GPUThread, true});
                    ust.bindings.push_back({"pg_is_bx", LoopAnnotation::GPUBlock, true});
                } else if (ri < rx_i) {
                    ust.reorder_vars.push_back(sa.rvars[ri].var);
                    ust.bindings.push_back({sa.rvars[ri].var, LoopAnnotation::GPUThread, true});
                } else {
                    ust.reorder_vars.push_back(sa.rvars[ri].var);
                    ust.bindings.push_back({sa.rvars[ri].var, LoopAnnotation::GPUBlock, true});
                }
            }
        }

        propose_stage_loops_func(
            cursor.out, "ParallelizeReduction:InjectiveScatter", node, std::move(ust),
            parallelism_delta_ns(ctx, node, 1, par_gain_pts),
            "mapped disjoint injective scatter onto GPU blocks/threads (.allow_race_conditions)",
            ScheduleLock::Stages | ScheduleLock::SplitFactors);
        return;
    }

    // CPU Injective Scatter: keep non-injective `piece` RVars outermost and `Serial`, vectorize
    // innermost injective `rx` by `V`, and parallelize outermost injective `ry` (or `rxo` in 1D).
    StageScheduleSpec ust;
    ust.stage_index = sa.stage_index;
    ust.allow_race_conditions = true;
    for (const DimBound &pd : sa.pure_dims) {
        ust.reorder_vars.push_back(pd.var);
    }

    const int nat_v = std::clamp(natural_vector_lanes(node, ctx.hw_model.raw_profile), 2, 16);
    const size_t rx_i = active_inj.front();
    const int64_t rx_ext = sa.rvars[rx_i].extent_est;
    int vec_f = nat_v;
    while (vec_f > 2 && rx_ext < vec_f) {
        vec_f >>= 1;
    }
    ust.splits.push_back(
        {sa.rvars[rx_i].var, "pg_is_rxo", "pg_is_rxi", vec_f, TailStrategy::GuardWithIf, true});
    ust.bindings.push_back({"pg_is_rxi", LoopAnnotation::Vectorize, true});

    int64_t par_est = vec_f;
    if (active_inj.size() >= 2) {
        const size_t ry_i = active_inj.back();
        for (size_t ri : inj_pool) {
            if (ri < rx_i) {
                ust.reorder_vars.push_back(sa.rvars[ri].var);
            }
        }
        ust.reorder_vars.push_back("pg_is_rxi");
        ust.reorder_vars.push_back("pg_is_rxo");
        for (size_t ri : inj_pool) {
            if (ri > rx_i && ri < ry_i) {
                ust.reorder_vars.push_back(sa.rvars[ri].var);
            }
        }
        ust.reorder_vars.push_back(sa.rvars[ry_i].var);
        if (ctx.hw_model.caps.supports_cpu_threads) {
            ust.bindings.push_back({sa.rvars[ry_i].var, LoopAnnotation::Parallel, true});
            par_est = saturating_mul_i64(par_est, sa.rvars[ry_i].extent_est);
        }
        for (size_t ri : inj_pool) {
            if (ri > ry_i) {
                ust.reorder_vars.push_back(sa.rvars[ri].var);
            }
        }
    } else {
        for (size_t ri : inj_pool) {
            if (ri < rx_i) {
                ust.reorder_vars.push_back(sa.rvars[ri].var);
            }
        }
        ust.reorder_vars.push_back("pg_is_rxi");
        ust.reorder_vars.push_back("pg_is_rxo");
        if (rx_ext >= 64 && rx_ext > vec_f && ctx.hw_model.caps.supports_cpu_threads) {
            ust.bindings.push_back({"pg_is_rxo", LoopAnnotation::Parallel, true});
            par_est = rx_ext;
        }
        for (size_t ri : inj_pool) {
            if (ri > rx_i) {
                ust.reorder_vars.push_back(sa.rvars[ri].var);
            }
        }
    }

    for (size_t ri : serial_outer_rvars) {
        ust.reorder_vars.push_back(sa.rvars[ri].var);
    }

    propose_stage_loops_func(
        cursor.out, "ParallelizeReduction:InjectiveScatter", node, std::move(ust),
        parallelism_delta_ns(ctx, node, 1, par_est),
        "vectorized/parallelized injective RVar domain (" + sa.rvars[rx_i].var +
            (has_serial_outer_rvar ? ") inside outer serial primitive RVar" : ") (.allow_race_conditions)"),
        ScheduleLock::Stages | ScheduleLock::SplitFactors);
}

void decide_fast_heap_subtile_loops(const DecisionCursor &cursor,
                                    const MappingWalkState &st,
                                    const FuncNode &hnode,
                                    const FuncScheduleSpec &hspec) {
    const TacticContext &ctx = cursor.ctx;
    if (st.is_gpu || hspec.placement != PlacementKind::ComputeRoot || hspec.stages.empty() ||
        hspec.has_lock(ScheduleLock::Stages) || hspec.has_lock(ScheduleLock::SplitFactors) ||
        hnode.root_bounds.empty()) {
        return;
    }
    const uint64_t fast_heap_cap = tier_budget_bytes(ctx, MemoryTierId::ThreadFastHeap);
    if (fast_heap_cap == 0) {
        return;
    }

    const StageScheduleSpec &hst0 = hspec.stages[0];
    const SimulatedStage hsim = simulate_stage_loops(hnode, ctx.trace, hst0);
    if (!hsim.valid || hsim.inner_to_outer.empty()) {
        return;
    }
    int outer_par_pos = -1;
    for (int k = 0; k < static_cast<int>(hsim.inner_to_outer.size()); ++k) {
        if (hsim.inner_to_outer[static_cast<size_t>(k)].annotation == LoopAnnotation::Parallel) {
            outer_par_pos = k;
        }
    }
    if (outer_par_pos < 0) {
        return;
    }

    const std::string &x_var = hnode.root_bounds[0].var;
    const int64_t ext_x = hnode.root_bounds[0].extent_est;
    const int h_vec = (std::max)(2, natural_vector_lanes(hnode, ctx.hw_model.raw_profile));
    if (ext_x < static_cast<int64_t>(h_vec) * 4) {
        return;
    }

    const SplitDirective *vec_sp = nullptr;
    for (const SplitDirective &sp : hst0.splits) {
        if (!sp.is_rvar && sp.old_var == x_var &&
            get_loop_annotation(hst0, sp.inner_var) == LoopAnnotation::Vectorize &&
            !is_fused_source_var(hst0, sp.outer_var) &&
            !is_var_referenced_externally(cursor.base, hnode.name, sp.outer_var)) {
            vec_sp = &sp;
            break;
        }
    }
    if (vec_sp == nullptr) {
        return;
    }

    for (const FuncNode &pnode : ctx.dag.nodes) {
        if (pnode.is_output || is_extern_func(pnode)) {
            continue;
        }
        const FuncScheduleSpec *pspec = cursor.base.find_func(pnode.name);
        if (!pspec ||
            (pspec->placement != PlacementKind::ComputeAt &&
             pspec->placement != PlacementKind::StoreAtComputeAt) ||
            pspec->compute_at_func != hnode.name ||
            (pspec->memory_type != MemoryType::Auto && pspec->memory_type != MemoryType::Heap) ||
            pspec->async_producer || pspec->has_lock(ScheduleLock::Placement) ||
            !nothing_anchored_to(cursor.base, pnode.name)) {
            continue;
        }

        const std::string store_var =
            (pspec->placement == PlacementKind::StoreAtComputeAt && !pspec->store_at_var.empty()) ?
                pspec->store_at_var :
                pspec->compute_at_var;
        int store_pos = -1;
        for (int k = 0; k < static_cast<int>(hsim.inner_to_outer.size()); ++k) {
            if (hsim.inner_to_outer[static_cast<size_t>(k)].var == store_var) {
                store_pos = k;
                break;
            }
        }
        if (store_pos < 0 || store_pos > outer_par_pos) {
            continue;
        }

        uint64_t cur_scratch = 0;
        if (ctx.estimate != nullptr) {
            if (const FuncEstimate *fe = ctx.estimate->find(pnode.topo_index);
                fe != nullptr && fe->alloc_bytes > 0) {
                cur_scratch = fe->alloc_bytes;
            }
        }
        if (cur_scratch == 0) {
            if (const auto fp = compute_loop_footprint(hnode, ctx.trace, hst0, store_var)) {
                cur_scratch = compute_box_bytes(
                    pnode, compute_exact_producer_box_extents(ctx.dag, pnode, hnode, fp->pure_box));
            }
        }
        if (cur_scratch <= fast_heap_cap) {
            continue;
        }

        const uint64_t target_cap =
            !pspec->has_lock(ScheduleLock::Storage) ? (std::min)(st.stack_budget, fast_heap_cap) : fast_heap_cap;
        const double shrink_ratio =
            static_cast<double>(target_cap) / static_cast<double>((std::max<uint64_t>)(1, cur_scratch));
        const int v_f = (std::max)(1, vec_sp->factor);
        const int raw_tile = static_cast<int>(
            std::floor(static_cast<double>(ext_x) * std::clamp(shrink_ratio * 0.85, 0.03125, 0.5)));
        const int scratch_tile = (std::max)(v_f * 2, (raw_tile / v_f) * v_f);
        const int sub_mult = scratch_tile / v_f;
        if (sub_mult < 2 || ext_x < static_cast<int64_t>(scratch_tile) * 2) {
            continue;
        }

        StageScheduleSpec sub_hst = hst0;
        const std::string sub_outer = "pg_mfs_xo";
        split_loop_in_place(sub_hst, vec_sp->outer_var, sub_outer, "pg_mfs_xi", sub_mult,
                            TailStrategy::GuardWithIf, /*is_rvar=*/false);
        for (LoopBinding &lb : sub_hst.bindings) {
            if (lb.var == vec_sp->outer_var && lb.annotation == LoopAnnotation::Parallel) {
                lb.var = sub_outer;
            }
        }
        auto it_sub = std::find(sub_hst.reorder_vars.begin(), sub_hst.reorder_vars.end(), sub_outer);
        auto it_anc = std::find(sub_hst.reorder_vars.begin(), sub_hst.reorder_vars.end(), pspec->compute_at_var);
        if (it_sub != sub_hst.reorder_vars.end() && it_anc != sub_hst.reorder_vars.end() &&
            it_sub + 1 < it_anc) {
            const std::string mv_var = *it_sub;
            sub_hst.reorder_vars.erase(it_sub);
            auto it_ins = std::find(sub_hst.reorder_vars.begin(), sub_hst.reorder_vars.end(), pspec->compute_at_var);
            sub_hst.reorder_vars.insert(it_ins, mv_var);
        }

        const auto sub_fp = compute_loop_footprint(hnode, ctx.trace, sub_hst, sub_outer);
        if (!sub_fp.has_value()) {
            continue;
        }
        const std::vector<int64_t> sub_pbox =
            compute_exact_producer_box_extents(ctx.dag, pnode, hnode, sub_fp->pure_box);
        const uint64_t sub_bytes = compute_box_bytes(pnode, sub_pbox);
        if (sub_bytes == 0 || sub_bytes > fast_heap_cap || sub_bytes >= cur_scratch) {
            continue;
        }

        const bool use_stack = (sub_bytes <= st.stack_budget && !pspec->has_lock(ScheduleLock::Storage));
        SetStagePlanOp host_op;
        host_op.func_idx = hnode.topo_index;
        host_op.plan = std::move(sub_hst);
        host_op.tile_x = scratch_tile;
        host_op.check_split_factors_lock = true;

        std::vector<EditOp> edits{std::move(host_op)};
        edits.push_back(make_compute_at_op(
            pnode.topo_index, hnode.name, sub_outer,
            use_stack ? MemoryType::Stack : MemoryType::Auto,
            /*hoist_storage=*/!use_stack, /*retile_after=*/true, /*retile_gpu_shared=*/false,
            FusionDepth::InnerSubtileComputeAt, sub_pbox));
        if (use_stack) {
            std::vector<BoundExtentSpec> sbounds;
            const std::vector<std::string> pargs = get_pure_storage_args(pnode);
            for (size_t d = 0; d < pargs.size() && d < sub_pbox.size() && d < pnode.root_bounds.size(); ++d) {
                if (sub_pbox[d] >= 1 &&
                    (d == 0 || !pnode.root_bounds[d].is_constant ||
                     sub_pbox[d] < pnode.root_bounds[d].extent_est)) {
                    sbounds.push_back(BoundExtentSpec{
                        pargs[d], static_cast<int>(sub_pbox[d]), /*storage_only=*/true});
                }
            }
            if (!sbounds.empty()) {
                edits.push_back(make_bounds_op(pnode.topo_index, std::move(sbounds)));
            }
        }
        cursor.emit(
            "TuneLoops:FastHeapSubtile", hnode, hnode.subgraph_id,
            tier_staging_delta_ns(ctx, cur_scratch, use_stack ? 3.0 : 2.5),
            "subtiled " + hnode.name + "." + x_var + " into " + std::to_string(scratch_tile) +
                "-element scratch tiles so " + pnode.name + " (" +
                format_bytes(static_cast<double>(sub_bytes)) + ") fits " +
                (use_stack ? std::string("Stack") : std::string("ThreadFastHeap")),
            std::move(edits), /*clear_compute_with=*/true,
            ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages |
                ScheduleLock::SplitFactors,
            {hnode.name, pnode.name});
        break;
    }
}

// -----------------------------------------------------------------------------
// CEGAR Loop Mapping (`UtilizationAndTail`, `VectorAndLocality`, `TileAndUnroll`)
// -----------------------------------------------------------------------------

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
        if (loop_var == rname || loop_var.rfind(rname + ".", 0) == 0 ||
            loop_var.rfind(rname + "_", 0) == 0) {
            is_rvar_out = true;
            if (sa.has_sequential_self_dep ||
                (ri < sa.rvar_is_associative.size() && !sa.rvar_is_associative[ri])) {
                is_sequential_rvar_out = true;
            }
        }
    }
}

void decide_cegar_utilization_and_locality(const DecisionCursor &cursor,
                                           const FuncNode &node,
                                           const FuncScheduleSpec &orig,
                                           const FuncProfileMetrics &metrics) {
    const TacticContext &ctx = cursor.ctx;
    if (node.is_extern || ctx.hw_model.caps.is_gpu ||
        orig.placement == PlacementKind::ComputeInline || orig.stages.empty()) {
        return;
    }
    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const double base_delta = -0.10 * stage_est_ns(ctx, node);
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    const int natural_v = (std::max)(2, natural_output_lanes(node, ctx.hw_model));
    const StageScheduleSpec &st0 = orig.stages[0];

    if (orig.placement == PlacementKind::ComputeRoot && eff_threads > 1) {
        const double eta = metrics.avg_active_threads > 0.0 ?
                               (metrics.avg_active_threads / static_cast<double>(eff_threads)) :
                               1.0;
        const bool underutilized =
            (eta < ctx.tuning.search.cegar_low_utilization_ratio) ||
            (metrics.parallel_tasks > 0 && static_cast<int>(metrics.parallel_tasks) < 2 * eff_threads);
        if (underutilized) {
            if (!orig.has_lock(ScheduleLock::Stages) && st0.fuses.empty() &&
                st0.reorder_vars.size() >= 3) {
                const std::string &v_inner = st0.reorder_vars[st0.reorder_vars.size() - 2];
                const std::string &v_outer = st0.reorder_vars.back();
                const LoopAnnotation a_inner = get_loop_annotation(st0, v_inner);
                const LoopAnnotation a_outer = get_loop_annotation(st0, v_outer);
                if (a_inner == LoopAnnotation::Serial &&
                    (a_outer == LoopAnnotation::Parallel || a_outer == LoopAnnotation::Serial) &&
                    !is_var_referenced_externally(cursor.base, node.name, v_inner) &&
                    !is_var_referenced_externally(cursor.base, node.name, v_outer)) {
                    StageScheduleSpec mst = st0;
                    const std::string par_fused = v_outer + "_cegar_par";
                    set_loop_annotation(mst, v_outer, LoopAnnotation::Serial);
                    mst.fuses.push_back(FuseDirective{v_inner, v_outer, par_fused});
                    mst.reorder_vars.pop_back();
                    mst.reorder_vars.back() = par_fused;
                    set_loop_annotation(mst, par_fused, LoopAnnotation::Parallel);
                    propose_stage_loops_func(
                        cursor.out, "TuneLoops:UtilizationAndTail", node, std::move(mst), base_delta,
                        "fused outer loops (" + v_inner + ", " + v_outer +
                            ") into parallel work to raise thread utilization",
                        ScheduleLock::Stages, /*clear_compute_with=*/true);
                }
            }
            if (!orig.has_lock(ScheduleLock::Stages) && st0.stage_index == 0 &&
                !ctx.hw_model.caps.sanitizer_active) {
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
                    if (dim_ext >= 2 * static_cast<int64_t>(sp.factor)) {
                        StageScheduleSpec mst = st0;
                        mst.splits[sp_i].tail = TailStrategy::ShiftInwards;
                        propose_stage_loops_func(
                            cursor.out, "TuneLoops:UtilizationAndTail", node, std::move(mst),
                            base_delta * 0.5,
                            "switched " + sp.old_var +
                                " split tail from GuardWithIf to ShiftInwards to remove boundary branches",
                            ScheduleLock::Stages, /*clear_compute_with=*/true);
                    }
                }
            }
            const int elem_bytes = (std::max)(1, !node.output_types.empty() ? node.output_types[0].bytes() : 4);
            const int cache_line_elems =
                (std::max)(natural_v,
                           (hw.cache_hierarchy.cache_line_bytes > 0 ? hw.cache_hierarchy.cache_line_bytes : 64) /
                               elem_bytes);
            if (!node.is_output && !node.root_bounds.empty() && orig.align_modulus < cache_line_elems &&
                !orig.has_lock(ScheduleLock::Storage)) {
                const std::string align_dim =
                    !orig.storage_order.empty() ? orig.storage_order[0] : node.root_bounds[0].var;
                propose_storage_layout_func(
                    cursor.out, "TuneLoops:UtilizationAndTail", node, {}, align_dim,
                    cache_line_elems, false, false, base_delta * 0.5,
                    "aligned storage along " + align_dim + " to " +
                        std::to_string(cache_line_elems) + "-element cache lines to prevent false sharing");
                cursor.out.back().stage = DecisionStage::Mapping;
            }
        }
    }

    const double alu_per_byte = estimate_func_alu_per_byte(node, metrics);
    const SearchConfig &stune = ctx.tuning.search;
    const bool has_traffic = (metrics.bytes_loaded + metrics.bytes_stored > 0);
    const bool is_scalarized =
        (metrics.vector_loads == 0 && metrics.vector_stores == 0 && metrics.scalar_stores > 0);
    if (is_scalarized || (has_traffic && alu_per_byte > stune.cegar_high_alu_per_byte)) {
        if (is_scalarized && !node.is_output && orig.placement == PlacementKind::ComputeAt &&
            !orig.compute_at_func.empty() && !orig.compute_at_var.empty()) {
            const FuncScheduleSpec *cons = cursor.base.find_func(orig.compute_at_func);
            if (cons != nullptr && !cons->stages.empty()) {
                const auto &rvars = cons->stages[0].reorder_vars;
                auto it = std::find(rvars.begin(), rvars.end(), orig.compute_at_var);
                if (it != rvars.end() && (it + 1) != rvars.end()) {
                    const std::string &outer_var = *(it + 1);
                    if (!is_fused_source_var(cons->stages[0], outer_var) && rvars.back() != outer_var) {
                        propose_sliding_window_func(
                            cursor.out, "TuneLoops:VectorAndLocality", node, node.subgraph_id,
                            orig.compute_at_func, rvars.back(), outer_var, "", 0, base_delta,
                            "hoisted scalarized producer to StoreAtComputeAt at " +
                                orig.compute_at_func + "." + outer_var + " to restore SIMD width",
                            ScheduleLock::Placement | ScheduleLock::Storage, /*clear_compute_with=*/true);
                        cursor.out.back().stage = DecisionStage::Mapping;
                    }
                }
            }
        }
        if (!orig.has_lock(ScheduleLock::Stages) && !orig.has_lock(ScheduleLock::SplitFactors)) {
            for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
                const SplitDirective &sp = st0.splits[sp_i];
                if (sp.is_rvar || get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
                    sp.factor <= natural_v || min_downstream_split_factor(st0, sp.inner_var) != 1) {
                    continue;
                }
                StageScheduleSpec mst = st0;
                mst.splits[sp_i].factor = natural_v;
                SetStagePlanOp op;
                op.func_idx = node.topo_index;
                op.plan = std::move(mst);
                op.check_split_factors_lock = true;
                if (orig.tile_x == sp.factor) {
                    op.tile_x = natural_v;
                }
                cursor.emit(
                    "TuneLoops:VectorAndLocality", node, node.subgraph_id, base_delta,
                    "trimmed vector split on " + sp.old_var + " from " + std::to_string(sp.factor) +
                        " to native " + std::to_string(natural_v) + " lanes to cut register spills",
                    {std::move(op)}, /*clear_compute_with=*/true,
                    ScheduleLock::Stages | ScheduleLock::SplitFactors, {node.name});
                break;
            }
        }
    }

    if (orig.placement == PlacementKind::ComputeRoot && !orig.has_lock(ScheduleLock::Stages) &&
        has_traffic && alu_per_byte < stune.cegar_low_alu_per_byte &&
        !node.root_bounds.empty() && node.root_bounds[0].extent_est >= natural_v * 32) {
        const std::string &x_var = node.root_bounds[0].var;
        const int sub_factor = (std::max)(2, stune.cegar_l2_subtile_factor);
        for (const SplitDirective &sp : st0.splits) {
            if (sp.is_rvar || sp.old_var != x_var ||
                get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
                is_fused_source_var(st0, sp.outer_var) ||
                is_var_referenced_externally(cursor.base, node.name, sp.outer_var)) {
                continue;
            }
            if (node.root_bounds[0].extent_est < static_cast<int64_t>(sp.factor * sub_factor * 2)) {
                break;
            }
            StageScheduleSpec mst = st0;
            const std::string x_out = sp.outer_var + "_l2o";
            split_loop_in_place(
                mst, sp.outer_var, x_out, sp.outer_var + "_l2i", sub_factor,
                st0.stage_index == 0 ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf,
                /*is_rvar=*/false);
            for (LoopBinding &lb : mst.bindings) {
                if (lb.var == sp.outer_var && lb.annotation == LoopAnnotation::Parallel) {
                    lb.var = x_out;
                }
            }
            SetStagePlanOp op;
            op.func_idx = node.topo_index;
            op.plan = std::move(mst);
            op.tile_x = sp.factor * sub_factor;
            cursor.emit(
                "TuneLoops:VectorAndLocality", node, node.subgraph_id, base_delta,
                "sub-tiled " + x_var + " into " + std::to_string(sp.factor * sub_factor) +
                    "-element L2 chunks to improve cache locality",
                {std::move(op)}, /*clear_compute_with=*/true, ScheduleLock::Stages, {node.name});
            break;
        }
    }
}

void decide_cegar_tile_and_unroll(const DecisionCursor &cursor,
                                  const FuncNode &node,
                                  const FuncScheduleSpec &orig) {
    const TacticContext &ctx = cursor.ctx;
    const HardwareModel &hw_model = ctx.hw_model;
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const bool is_gpu = hw_model.caps.is_gpu;
    if (orig.placement == PlacementKind::ComputeInline || orig.stages.empty() ||
        orig.has_lock(ScheduleLock::SplitFactors) || orig.has_lock(ScheduleLock::Stages) ||
        node.stages.empty() || node.stages[0].pure_dims.empty()) {
        return;
    }

    const double base_delta = -0.08 * stage_est_ns(ctx, node);
    const int natural_v = natural_output_lanes(node, hw_model);
    bool has_gpu_block_reg_link = is_gpu && orig.memory_type == MemoryType::Register;
    if (is_gpu && !has_gpu_block_reg_link) {
        for (const FuncScheduleSpec &fs : cursor.base.funcs) {
            if (fs.placement == PlacementKind::ComputeAt && fs.compute_at_func == node.name &&
                fs.memory_type == MemoryType::Register) {
                has_gpu_block_reg_link = true;
                break;
            }
        }
    }

    auto emit_axis_resize = [&](const std::string &dim, bool is_x_axis, int skip_split) -> int {
        const StageScheduleSpec &st0 = orig.stages[0];
        const int cur_tile = is_x_axis ? orig.tile_x : orig.tile_y;
        const int cross = (std::max)(1, is_x_axis ? orig.tile_y : orig.tile_x);
        const int max_factor = is_x_axis ? ttune.max_tile_x_factor : ttune.max_tile_y_factor;
        int split_idx = -1;
        for (size_t i = 0; i < st0.splits.size(); ++i) {
            if (static_cast<int>(i) == skip_split) {
                continue;
            }
            const SplitDirective &sp = st0.splits[i];
            if (!sp.is_rvar && (sp.old_var == dim || (cur_tile > 1 && sp.factor == cur_tile))) {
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
        const int min_f = (std::max)(inner_min, inner_ann == LoopAnnotation::Vectorize ? (is_x_axis ? natural_v : 1) :
                                                                                         (is_x_axis ? 2 : 1));
        for (int new_f : {(std::max)(1, old_f / 2), old_f * 2}) {
            if (new_f < min_f || new_f > max_factor || new_f == old_f ||
                (is_x_axis && inner_min > 1 && (new_f % inner_min) != 0)) {
                continue;
            }
            if (is_gpu && inner_ann == LoopAnnotation::GPULane && new_f > hw_model.caps.warp_width) {
                continue;
            }
            if (is_gpu && (inner_ann == LoopAnnotation::GPUThread || inner_ann == LoopAnnotation::GPULane) &&
                new_f * cross > (std::max)(ttune.min_gpu_threads_per_block,
                                           hw_model.caps.max_gpu_workgroup_threads)) {
                continue;
            }
            StageScheduleSpec mst = st0;
            mst.splits[static_cast<size_t>(split_idx)].factor = new_f;
            SetStagePlanOp op;
            op.func_idx = node.topo_index;
            op.plan = std::move(mst);
            op.tile_x = is_x_axis ? new_f : -1;
            op.tile_y = is_x_axis ? -1 : new_f;
            op.resync_gpu_shared = true;
            op.check_split_factors_lock = true;
            op.adjust_fold_dim = dim;
            cursor.emit("TuneLoops:TileAndUnroll", node, node.subgraph_id, base_delta,
                        "resized " + dim + " tile split from " + std::to_string(old_f) +
                            " to " + std::to_string(new_f),
                        {std::move(op)}, /*clear_compute_with=*/true,
                        ScheduleLock::Stages | ScheduleLock::SplitFactors, {node.name});
        }
        return split_idx;
    };

    if (!has_gpu_block_reg_link) {
        const int tx_idx = emit_axis_resize(node.stages[0].pure_dims[0].var, true, -1);
        if (node.stages[0].pure_dims.size() >= 2) {
            emit_axis_resize(node.stages[0].pure_dims[1].var, false, tx_idx);
        }
    }

    const size_t target_stage_pos = orig.stages.size() > 1 ? (orig.stages.size() - 1) : 0;
    const StageScheduleSpec &active_st = orig.stages[target_stage_pos];
    int existing_unroll_split = -1;
    std::string existing_unroll_var;
    for (size_t i = 0; i < active_st.splits.size(); ++i) {
        const SplitDirective &sp = active_st.splits[i];
        if (has_gpu_block_reg_link && !sp.is_rvar) {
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
                if (db.var == usp.old_var && db.extent_est == usp.factor &&
                    db.extent_est <= ctx.tuning.grammar.specialize_max_const_extent) {
                    existing_unroll_split = -2;
                    break;
                }
            }
        }
    }

    for (int u : {1, 2, 4}) {
        if (u == orig.unroll_factor || existing_unroll_split == -2) {
            continue;
        }
        if (existing_unroll_split >= 0) {
            StageScheduleSpec new_st = active_st;
            if (u == 1) {
                set_loop_annotation(new_st, existing_unroll_var, LoopAnnotation::Serial);
            } else {
                new_st.splits[static_cast<size_t>(existing_unroll_split)].factor = u;
                set_loop_annotation(new_st, existing_unroll_var, LoopAnnotation::Unroll);
            }
            SetStagePlanOp op;
            op.func_idx = node.topo_index;
            op.plan = std::move(new_st);
            op.unroll_factor = u;
            op.resync_gpu_shared = true;
            op.check_split_factors_lock = true;
            cursor.emit(
                "TuneLoops:TileAndUnroll", node, node.subgraph_id, base_delta,
                u == 1 ? ("removed unroll on " + existing_unroll_var + " to reduce register pressure") :
                         ("adjusted unroll factor on " + existing_unroll_var + " to " + std::to_string(u)),
                {std::move(op)}, /*clear_compute_with=*/false,
                ScheduleLock::Stages | ScheduleLock::SplitFactors, {node.name});
            continue;
        }
        if (u <= 1) {
            continue;
        }
        for (const std::string &rv : active_st.reorder_vars) {
            if (get_loop_annotation(active_st, rv) != LoopAnnotation::Serial ||
                is_fused_source_var(active_st, rv) ||
                is_var_referenced_externally(cursor.base, node.name, rv)) {
                continue;
            }
            bool is_rvar = false;
            bool is_seq_rvar = false;
            classify_stage_loop_rvar(node, active_st.stage_index, rv, is_rvar, is_seq_rvar);
            if (is_seq_rvar || (has_gpu_block_reg_link && !is_rvar)) {
                continue;
            }
            StageScheduleSpec new_st = active_st;
            const std::string u_inner = rv + "_cd_ui";
            split_loop_in_place(new_st, rv, rv + "_cd_uo", u_inner, u, TailStrategy::GuardWithIf, is_rvar);
            set_loop_annotation(new_st, u_inner, LoopAnnotation::Unroll, is_rvar);
            SetStagePlanOp op;
            op.func_idx = node.topo_index;
            op.plan = std::move(new_st);
            op.unroll_factor = u;
            cursor.emit("TuneLoops:TileAndUnroll", node, node.subgraph_id, base_delta,
                        "unrolled " + rv + " by " + std::to_string(u) +
                            "x for instruction-level parallelism",
                        {std::move(op)}, /*clear_compute_with=*/false,
                        ScheduleLock::Stages | ScheduleLock::SplitFactors, {node.name});
            break;
        }
    }
}

// Single-node algebraic mapping router (`Pure | Scan | Contraction | Scatter`).
void decide_node_mapping(const DecisionCursor &cursor,
                         MappingWalkState &st,
                         const FuncNode &node,
                         const FuncScheduleSpec &orig) {
    const bool in_target_sg =
        (cursor.ctx.target_subgraph_id < 0 || node.subgraph_id == cursor.ctx.target_subgraph_id);
    if (in_target_sg && st.want_loops) {
        decide_sliding_ring_fold(cursor, node, orig);
        decide_fast_heap_subtile_loops(cursor, st, node, orig);
        decide_root_tile_or_coarsen(cursor, st, node, orig);
        decide_invert_broadcast(cursor, node, orig);
    }

    const Type out_t = widest_output_type(node);
    bool handled_contraction_blocking = false;
    bool handled_scatter_privatization = false;
    bool recorded_scan_pair = false;

    for (const StageAnalysis &sa : node.stages) {
        switch (classify_stage_algebra(sa)) {
        case MappingAlgebraKind::Pure: {
            if (in_target_sg && st.want_tile_red && !orig.has_lock(ScheduleLock::Stages)) {
                for (const ComputeUnitSpec *unit :
                     cursor.ctx.hw_model.caps.matching_units_for_stage(sa.algebra, out_t)) {
                    if (unit->kind == ComputeUnitKind::StreamingSIMD) {
                        decide_sme_streaming_unit(cursor, node, orig, sa, *unit);
                    }
                }
            }
            break;
        }
        case MappingAlgebraKind::Scan: {
            if (st.want_loops && !recorded_scan_pair) {
                maybe_record_scan_transpose_pair(cursor.ctx, cursor.base, node, orig,
                                                 st.scan_transpose_pairs);
                recorded_scan_pair = true;
            }
            break;
        }
        case MappingAlgebraKind::Contraction: {
            if (st.want_tile_red && !orig.has_lock(ScheduleLock::Stages)) {
                for (const ComputeUnitSpec *unit :
                     cursor.ctx.hw_model.caps.matching_units_for_stage(sa.algebra, out_t)) {
                    if (in_target_sg && unit->kind == ComputeUnitKind::StreamingSIMD) {
                        decide_sme_streaming_unit(cursor, node, orig, sa, *unit);
                    } else if (unit->kind == ComputeUnitKind::MatrixTile &&
                               sa.stage_index == 1 && node.stages.size() == 2 &&
                               ((sa.pure_dims.size() == 2 && sa.rvars.size() == 1) ||
                                (st.is_gpu && sa.pure_dims.size() == 3 && !sa.rvars.empty()))) {
                        decide_matrix_tile_unit(cursor, st, node, sa, *unit);
                    }
                }
                if (!handled_contraction_blocking) {
                    decide_accumulator_blocking(cursor, st, node, orig);
                    decide_block_register_accumulator(cursor, st, node, orig);
                    handled_contraction_blocking = true;
                }
                if (in_target_sg) {
                    decide_reg_chunked_col_reduction(cursor, st, node, orig, sa);
                    decide_rvar_chunking(cursor, node, orig, sa);
                }
            }
            if (in_target_sg && st.want_par_red) {
                decide_starved_rfactor_stage(cursor, st, node, orig, sa);
                decide_atomic_stage(cursor, st, node, orig, sa);
            }
            break;
        }
        case MappingAlgebraKind::Scatter: {
            if (in_target_sg && st.want_par_red) {
                if (!handled_scatter_privatization) {
                    decide_scatter_privatization(cursor, st, node, orig);
                    handled_scatter_privatization = true;
                }
                decide_injective_scatter_stage(cursor, st, node, orig, sa);
                decide_starved_rfactor_stage(cursor, st, node, orig, sa);
                decide_atomic_stage(cursor, st, node, orig, sa);
                decide_warp_lane_scatter_stage(cursor, st, node, orig, sa);
            }
            break;
        }
        }
    }
}

bool feeds_target_subgraph_epilogue(const FuncGraphInfo &dag,
                                    const FuncNode &node,
                                    int target_sg,
                                    int max_hops) {
    if (node.stages.size() < 2 || node.consumers.size() != 1) {
        return false;
    }
    const FuncNode *cur = &node;
    for (int hop = 0; hop < max_hops && cur->consumers.size() == 1; ++hop) {
        const FuncNode *nxt = dag.find_node(cur->consumers[0]);
        if (nxt == nullptr) {
            return false;
        }
        if (nxt->subgraph_id == target_sg) {
            return true;
        }
        cur = nxt;
    }
    return false;
}

}  // namespace

void make_mapping_proposals(const TacticContext &ctx,
                            const ScheduleTree &base_tree,
                            std::vector<Proposal> &out) {
    const DecisionCursor cursor{ctx, base_tree, out, ctx.missed_log, DecisionStage::Mapping};

    if (ctx.wants_seed()) {
        MappingWalkState st(ctx);
        if (st.want_loops || st.want_tile_red || st.want_par_red) {
            for (const FuncNode &node : ctx.dag.nodes) {
                if (is_extern_func(node) || node.stages.empty()) {
                    continue;
                }
                if (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id &&
                    !feeds_target_subgraph_epilogue(
                        ctx.dag, node, ctx.target_subgraph_id,
                        (std::max)(2, ctx.tuning.func_graph.max_contraction_epilogue_hops))) {
                    continue;
                }
                if (const FuncScheduleSpec *orig = base_tree.find_func(node.name)) {
                    decide_node_mapping(cursor, st, node, *orig);
                }
            }
            if (st.want_loops) {
                emit_scan_transpose_proposals(cursor, st);
            }
        }
    }

    if (ctx.wants_cegar() && ctx.matches_triggers(kTuneLoopsTriggers)) {
        for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
            if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig) {
                continue;
            }
            const FuncProfileMetrics metrics = lookup_func_metrics(ctx, node.name);
            decide_cegar_utilization_and_locality(cursor, node, *orig, metrics);
            decide_cegar_tile_and_unroll(cursor, node, *orig);
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
