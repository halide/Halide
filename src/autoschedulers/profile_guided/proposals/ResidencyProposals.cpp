#include "proposals/ResidencyProposals.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "estimates/Estimates.h"
#include "proposals/Builders.h"
#include "schedule/Simulation.h"
#include "synthesis/StorageGPU.h"
#include "synthesis/Tiling.h"
#include "tactics/TacticSupport.h"
#include "util/Format.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

bool wrap_edge_supports_async_copy(const FuncNode &node,
                                   const FuncNode *anchor,
                                   const StagingSpec &vn,
                                   const HardwareCapabilities &caps) {
    if (vn.kind != StagingKind::WrapEdge || vn.memory_type != MemoryType::GPUShared ||
        caps.async_copy_units.empty() || node.num_tuple_elements != 1 ||
        node.has_boundary_clamp_select || is_extern_func(node)) {
        return false;
    }
    if (node.stages.empty() || !node.stages[0].algebra.branch_folding.is_identity_image_wrapper) {
        return false;
    }
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const int64_t ext0 = !node.root_bounds.empty() ? node.root_bounds[0].extent_est : 0;
    const bool anchor_const =
        (anchor != nullptr && !anchor->root_bounds.empty() && anchor->root_bounds[0].is_constant) ||
        (!node.root_bounds.empty() && node.root_bounds[0].is_constant);
    for (const AsyncCopySpec &spec : caps.async_copy_units) {
        if (spec.can_transfer_vector(elem_bytes, (std::max)(1, vn.vec_lanes), ext0, vn.bx, anchor_const) ||
            spec.can_transfer_scalar(elem_bytes)) {
            return true;
        }
    }
    return false;
}

namespace {

constexpr uint32_t kStageOperandTriggers =
    TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::MemoryBound |
    TacticTrigger::ComputeBound | TacticTrigger::GatherScatter;

constexpr uint32_t kReorderStorageTriggers =
    TacticTrigger::CegarPhase | TacticTrigger::GatherScatter | TacticTrigger::MemoryBound;

struct ResidencyWalkState {
    bool is_gpu = false;
    uint64_t stack_budget = 0;
    uint64_t l1_budget = 0;
    uint64_t l2_budget = 0;
    uint64_t shared_budget = 0;
    uint64_t edge_cap = 0;
    uint64_t rvar_tier_budget = 0;
    uint64_t ext_gather_cap = 0;
    int64_t min_stencil_span = 2;
    int edge_staged_count = 0;
    int rvar_slice_count = 0;
    int ext_gather_count = 0;
    std::map<std::pair<std::string, std::string>, std::vector<std::pair<int, size_t>>> async_by_anchor;

    explicit ResidencyWalkState(const TacticContext &ctx)
        : is_gpu(ctx.hw_model.caps.is_gpu),
          stack_budget(tier_budget_bytes(ctx, MemoryTierId::CPUStack)),
          l1_budget(tier_budget_bytes(ctx, MemoryTierId::L1D)),
          l2_budget(tier_budget_bytes(ctx, MemoryTierId::L2)),
          shared_budget(tier_budget_bytes(ctx, MemoryTierId::GPUShared)),
          min_stencil_span((std::max<int64_t>)(2, ctx.tuning.tactics.multi_consumer_stencil_min_area)) {
        const uint64_t hw_sh = ctx.hw_model.raw_profile.gpu.threadgroup_memory_bytes > 0 ?
                                   ctx.hw_model.raw_profile.gpu.threadgroup_memory_bytes :
                                   shared_budget;
        edge_cap = is_gpu ? hw_sh : stack_budget;
        rvar_tier_budget = is_gpu ? shared_budget : l2_budget;
        ext_gather_cap = is_gpu ? (shared_budget / 2) : (std::min)(stack_budget, l1_budget);
    }
};

void decide_memory_tier_promotion(const DecisionCursor &cursor,
                                  const ResidencyWalkState &st,
                                  const FuncNode &node,
                                  const FuncScheduleSpec &orig) {
    if ((cursor.ctx.target_subgraph_id >= 0 && node.subgraph_id != cursor.ctx.target_subgraph_id) ||
        node.is_output || orig.placement != PlacementKind::ComputeAt ||
        orig.memory_type != MemoryType::Auto || orig.has_lock(ScheduleLock::Storage) ||
        orig.est_l1_bytes == 0) {
        return;
    }
    const uint64_t bytes = orig.est_l1_bytes;
    if (!st.is_gpu && bytes <= st.stack_budget && !orig.hoist_storage) {
        cursor.emit(
            "StageOperand:MemoryTierPromotion", node, node.subgraph_id,
            tier_staging_delta_ns(cursor.ctx, bytes, 2.0),
            "promoted nested tile buffer (" + format_bytes(static_cast<double>(bytes)) + " <= " +
                format_bytes(static_cast<double>(st.stack_budget)) +
                " stack budget) to MemoryType::Stack",
            {make_mem_type_op(node.topo_index, MemoryType::Stack)}, /*clear_compute_with=*/false,
            ScheduleLock::Storage, {node.name});
    } else if (st.is_gpu && bytes <= st.shared_budget / 2) {
        cursor.emit(
            "StageOperand:MemoryTierPromotion", node, node.subgraph_id,
            tier_staging_delta_ns(cursor.ctx, bytes, 3.0),
            "promoted nested GPU tile (" + format_bytes(static_cast<double>(bytes)) +
                ") to GPUShared memory for cross-thread reuse",
            {make_mem_type_op(node.topo_index, MemoryType::GPUShared)}, /*clear_compute_with=*/false,
            ScheduleLock::Storage, {node.name});
    }
}

int find_single_reused_read_stage(const FuncNode &pnode,
                                  const FuncNode &cnode,
                                  int64_t min_stencil_span,
                                  bool is_gpu) {
    bool has_reuse = false;
    std::set<int> reading_stages;
    for (const EdgeFootprint &ef : cnode.incoming_edges) {
        if (ef.producer_name != pnode.name) {
            continue;
        }
        reading_stages.insert(ef.consumer_stage);
        const int64_t sx = ef.stencil_span_per_dim.size() >= 1 ? ef.stencil_span_per_dim[0] : 1;
        const int64_t sy = ef.stencil_span_per_dim.size() >= 2 ? ef.stencil_span_per_dim[1] : 1;
        const bool has_spatial_reuse = (sx >= 2 || sy >= 2 || ef.is_upsample || ef.is_downsample);
        if (ef.binds_rvar_to_pure_dim || sx >= min_stencil_span || sy >= min_stencil_span ||
            (ef.call_site_count >= 2 && (!is_gpu || has_spatial_reuse))) {
            has_reuse = true;
        } else if (!is_gpu) {
            has_reuse |= std::any_of(ef.stencil_span_per_dim.begin(), ef.stencil_span_per_dim.end(),
                                     [&](int64_t sp) { return sp >= min_stencil_span; });
        }
    }
    return (has_reuse && reading_stages.size() == 1) ? *reading_stages.begin() : -1;
}

std::string find_stage_staging_anchor_var(const FuncNode &anchor_node,
                                          const TraceReport *trace,
                                          const StageScheduleSpec &read_st,
                                          bool is_gpu) {
    const SimulatedStage sim = simulate_stage_loops(anchor_node, trace, read_st);
    if (!sim.valid || sim.inner_to_outer.empty()) {
        return {};
    }
    if (is_gpu) {
        return find_simulated_loop(sim, LoopAnnotation::GPUBlock, /*from_outer=*/false);
    }
    int par_pos = -1;
    std::string outer_var;
    for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
        if (sim.inner_to_outer[k].annotation == LoopAnnotation::Parallel) {
            par_pos = k;
            outer_var = sim.inner_to_outer[k].var;
            break;
        }
    }
    if (par_pos < 0) {
        outer_var = sim.inner_to_outer.back().var;
        par_pos = static_cast<int>(sim.inner_to_outer.size()) - 1;
    }
    for (int k = par_pos - 1; k >= 0; --k) {
        if (!sim.inner_to_outer[k].is_rvar &&
            sim.inner_to_outer[k].annotation == LoopAnnotation::Serial) {
            return sim.inner_to_outer[k].var;
        }
    }
    return outer_var;
}

bool edge_is_subspace_invariant(const FuncNode &pnode,
                                const FuncNode &cnode,
                                const EdgeFootprint &ef) {
    if (ef.has_data_dependent_gather) {
        return false;
    }
    if (pnode.root_bounds.size() < cnode.root_bounds.size()) {
        return true;
    }
    if (pnode.root_bounds.size() > cnode.root_bounds.size()) {
        return false;
    }
    for (const DimRelation &dr : ef.relation.dims) {
        if (dr.is_data_dependent()) {
            return false;
        }
    }
    const int n_cpure = static_cast<int>((std::min<size_t>)(30, cnode.root_bounds.size()));
    for (int cd = 0; cd < n_cpure; ++cd) {
        if (cnode.root_bounds[static_cast<size_t>(cd)].extent_est < 2) {
            continue;
        }
        const uint32_t bit = uint32_t{1} << cd;
        const bool any_uses_cd = std::any_of(
            ef.relation.dims.begin(), ef.relation.dims.end(),
            [&](const DimRelation &dr) { return (dr.var_dep_mask & bit) != 0; });
        if (!any_uses_cd) {
            return true;
        }
    }
    return false;
}

int find_subspace_invariant_read_stage(const FuncNode &pnode,
                                       const FuncNode &cnode,
                                       std::vector<const EdgeFootprint *> &edges_out) {
    edges_out.clear();
    std::set<int> reading_stages;
    bool all_subspace = false;
    for (const EdgeFootprint &ef : cnode.incoming_edges) {
        if (ef.producer_name != pnode.name) {
            continue;
        }
        reading_stages.insert(ef.consumer_stage);
        if (!edge_is_subspace_invariant(pnode, cnode, ef)) {
            return -1;
        }
        edges_out.push_back(&ef);
        all_subspace = true;
    }
    return (all_subspace && reading_stages.size() == 1) ? *reading_stages.begin() : -1;
}

std::string find_subspace_staging_anchor_var(const FuncNode &anchor_node,
                                             const TraceReport *trace,
                                             const StageScheduleSpec &read_st,
                                             bool is_gpu) {
    const SimulatedStage sim = simulate_stage_loops(anchor_node, trace, read_st);
    if (!sim.valid || sim.inner_to_outer.empty()) {
        return {};
    }
    if (is_gpu) {
        return find_simulated_loop(sim, LoopAnnotation::GPUBlock, /*from_outer=*/false);
    }
    for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
        if (sim.inner_to_outer[static_cast<size_t>(k)].annotation == LoopAnnotation::Parallel) {
            return sim.inner_to_outer[static_cast<size_t>(k)].var;
        }
    }
    return sim.inner_to_outer.back().var;
}

void attach_stack_wrapper_bounds(const FuncNode &pnode,
                                 const std::vector<int64_t> &pbox,
                                 StagingSpec &wrap) {
    const std::vector<std::string> pargs = get_pure_storage_args(pnode);
    for (size_t d = 0; d < pargs.size() && d < pbox.size() && d < pnode.root_bounds.size(); ++d) {
        if (pbox[d] >= 1) {
            wrap.bound_extents.push_back(
                BoundExtentSpec{pargs[d], static_cast<int>(pbox[d]), /*storage_only=*/true});
        }
    }
}

void decide_subspace_table_hoisting(const DecisionCursor &cursor,
                                    ResidencyWalkState &st,
                                    const FuncNode &pnode,
                                    const FuncScheduleSpec &pspec) {
    const TacticContext &ctx = cursor.ctx;
    if (st.edge_staged_count >= ctx.tuning.tactics.external_gather_max_producers ||
        pnode.is_output || pnode.has_boundary_clamp_select || pnode.consumers.empty() ||
        pspec.has_lock(ScheduleLock::Placement) || has_staging(pspec, StagingKind::WrapEdge)) {
        return;
    }

    const bool is_raw_wrap = pnode.is_wrapper && pnode.producers.empty();
    if (pspec.placement != PlacementKind::ComputeRoot &&
        pspec.placement != PlacementKind::ComputeInline && !is_raw_wrap) {
        return;
    }

    // CPU `ComputeInline` -> `ComputeRoot` (vectorized) hoisting for L1-resident 1D/subspace
    // tables & matrices with full-domain `reuse_ratio >= 2.0` across higher-dimensional consumers.
    if (!st.is_gpu && pspec.placement == PlacementKind::ComputeInline && !pnode.is_wrapper &&
        !pnode.root_bounds.empty() && pnode.estimated_root_bytes > 0 &&
        static_cast<uint64_t>(pnode.estimated_root_bytes) <= st.l1_budget) {
        std::vector<int64_t> root_pbox;
        root_pbox.reserve(pnode.root_bounds.size());
        for (const DimBound &db : pnode.root_bounds) {
            root_pbox.push_back((std::max<int64_t>)(1, db.extent_est));
        }
        double max_root_reuse = 0.0;
        int best_sg_id = pnode.subgraph_id;
        for (const std::string &cname : pnode.consumers) {
            const FuncNode *cn = ctx.dag.find_node(cname);
            if (!cn || is_extern_func(*cn)) {
                continue;
            }
            std::vector<int64_t> root_cbox;
            root_cbox.reserve(cn->root_bounds.size());
            for (const DimBound &db : cn->root_bounds) {
                root_cbox.push_back((std::max<int64_t>)(1, db.extent_est));
            }
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name == pnode.name &&
                    edge_is_subspace_invariant(pnode, *cn, ef)) {
                    const double r = ef.relation.reuse_ratio(root_cbox, root_pbox);
                    if (r > max_root_reuse) {
                        max_root_reuse = r;
                        best_sg_id = cn->subgraph_id;
                    }
                }
            }
        }
        if (max_root_reuse >= 2.0 &&
            (ctx.target_subgraph_id < 0 || pnode.subgraph_id == ctx.target_subgraph_id ||
             best_sg_id == ctx.target_subgraph_id)) {
            const uint64_t root_bytes =
                static_cast<uint64_t>((std::max<int64_t>)(64, pnode.estimated_root_bytes));
            cursor.emit(
                "StageOperand:EdgeOperand", pnode, best_sg_id,
                tier_staging_delta_ns(ctx, root_bytes, 2.5),
                "hoisted inlined subspace/axis table (" + format_bytes(static_cast<double>(root_bytes)) +
                    ", reuse=" + std::to_string(static_cast<int>(max_root_reuse)) +
                    "x) to vectorized ComputeRoot",
                {PlaceRootOp{pnode.topo_index, /*keep_loops=*/false}},
                /*clear_compute_with=*/false, ScheduleLock::Placement, {pnode.name});
        }
    }

    if (pnode.consumers.size() != 1 || pspec.has_lock(ScheduleLock::Storage)) {
        return;
    }
    const FuncNode *cnode = ctx.dag.find_node(pnode.consumers[0]);
    if (!cnode || is_extern_func(*cnode) ||
        (ctx.target_subgraph_id >= 0 && cnode->subgraph_id != ctx.target_subgraph_id &&
         pnode.subgraph_id != ctx.target_subgraph_id)) {
        return;
    }
    const FuncScheduleSpec *cspec = cursor.base.find_func(cnode->name);
    if (!cspec || cspec->placement == PlacementKind::ComputeInline || cspec->stages.empty()) {
        return;
    }

    std::vector<const EdgeFootprint *> sub_edges;
    const int read_stage = find_subspace_invariant_read_stage(pnode, *cnode, sub_edges);
    if (read_stage < 0 || sub_edges.empty()) {
        return;
    }

    const FuncNode *anchor_node = cnode;
    const FuncScheduleSpec *anchor_spec = cspec;
    if (cspec->placement != PlacementKind::ComputeRoot) {
        if (cspec->placement != PlacementKind::ComputeAt || cspec->compute_at_func.empty()) {
            return;
        }
        anchor_node = ctx.dag.find_node(cspec->compute_at_func);
        anchor_spec = anchor_node ? cursor.base.find_func(anchor_node->name) : nullptr;
        if (!anchor_node || !anchor_spec ||
            anchor_spec->placement != PlacementKind::ComputeRoot || anchor_spec->stages.empty()) {
            return;
        }
    }
    const StageScheduleSpec *read_st =
        find_stage_spec(*anchor_spec, (anchor_node == cnode) ? read_stage : 0);
    if (read_st == nullptr) {
        return;
    }
    const std::string at_var =
        find_subspace_staging_anchor_var(*anchor_node, ctx.trace, *read_st, st.is_gpu);
    if (at_var.empty()) {
        return;
    }
    const auto loop_fp = compute_loop_footprint(*anchor_node, ctx.trace, *read_st, at_var);
    if (!loop_fp.has_value()) {
        return;
    }
    const std::vector<int64_t> cbox =
        (anchor_node == cnode) ?
            loop_fp->pure_box :
            compute_exact_producer_box_extents(ctx.dag, *cnode, *anchor_node, loop_fp->pure_box);
    const std::vector<int64_t> pbox =
        compute_exact_producer_box_extents(ctx.dag, pnode, *anchor_node, loop_fp->pure_box);
    double best_tile_reuse = 0.0;
    for (const EdgeFootprint *ef : sub_edges) {
        best_tile_reuse = (std::max)(best_tile_reuse, ef->relation.reuse_ratio(cbox, pbox));
    }
    if (best_tile_reuse < 2.0) {
        return;
    }
    const uint64_t box_bytes = compute_box_bytes(pnode, pbox);
    const uint64_t cap = st.is_gpu ? st.shared_budget : st.stack_budget;
    if (box_bytes == 0 || box_bytes > cap) {
        return;
    }

    StagingSpec wrap = build_edge_staging_spec(
        ctx, pnode, pspec.placement, *anchor_node, *anchor_spec, {cnode->name}, at_var, pbox,
        box_bytes, st.is_gpu ? MemoryType::GPUShared : MemoryType::Stack);
    if (!st.is_gpu) {
        attach_stack_wrapper_bounds(pnode, pbox, wrap);
    }
    const bool is_async = (wrap.memory_type == MemoryType::GPUSharedAsync);
    cursor.emit(
        "StageOperand:EdgeOperand", pnode, cnode->subgraph_id,
        tier_staging_delta_ns(ctx, box_bytes, 3.0),
        "staged subspace/axis operand (" + format_bytes(static_cast<double>(box_bytes)) +
            ", reuse=" + std::to_string(static_cast<int>(best_tile_reuse)) + "x) in " +
            (is_async  ? std::string("GPUSharedAsync") :
             st.is_gpu ? std::string("GPUShared") :
                         std::string("Stack")) +
            " via .in(" + cnode->name + ") at " + anchor_node->name + "." + at_var,
        {AddStagingOp{pnode.topo_index, std::move(wrap)}}, /*clear_compute_with=*/false,
        ScheduleLock::Placement | ScheduleLock::Storage, {pnode.name, cnode->name});
    ++st.edge_staged_count;
}

void decide_edge_operand_staging(const DecisionCursor &cursor,
                                 ResidencyWalkState &st,
                                 const FuncNode &pnode,
                                 const FuncScheduleSpec &pspec) {
    const TacticContext &ctx = cursor.ctx;
    if (st.edge_staged_count >= ctx.tuning.tactics.external_gather_max_producers ||
        pnode.is_output) {
        return;
    }
    if (pnode.consumers.size() != 1) {
        decide_subspace_table_hoisting(cursor, st, pnode, pspec);
        return;
    }
    const bool is_gpu_raw_wrap = st.is_gpu && pnode.is_wrapper && pnode.producers.empty();
    if ((pspec.placement != PlacementKind::ComputeRoot && !is_gpu_raw_wrap) ||
        pspec.has_lock(ScheduleLock::Placement) || has_staging(pspec, StagingKind::WrapEdge)) {
        decide_subspace_table_hoisting(cursor, st, pnode, pspec);
        return;
    }
    const FuncNode *cnode = ctx.dag.find_node(pnode.consumers[0]);
    if (!cnode || is_extern_func(*cnode) ||
        (ctx.target_subgraph_id >= 0 && cnode->subgraph_id != ctx.target_subgraph_id &&
         pnode.subgraph_id != ctx.target_subgraph_id)) {
        return;
    }
    const FuncScheduleSpec *cspec = cursor.base.find_func(cnode->name);
    if (!cspec || cspec->stages.empty()) {
        return;
    }
    const FuncNode *anchor_node = cnode;
    const FuncScheduleSpec *anchor_spec = cspec;
    if (cspec->placement != PlacementKind::ComputeRoot) {
        if (!is_gpu_raw_wrap || cspec->placement != PlacementKind::ComputeAt ||
            cspec->compute_at_func.empty()) {
            decide_subspace_table_hoisting(cursor, st, pnode, pspec);
            return;
        }
        anchor_node = ctx.dag.find_node(cspec->compute_at_func);
        anchor_spec = anchor_node ? cursor.base.find_func(anchor_node->name) : nullptr;
        if (!anchor_node || !anchor_spec ||
            anchor_spec->placement != PlacementKind::ComputeRoot || anchor_spec->stages.empty()) {
            return;
        }
    }

    const int reuse_stage = find_single_reused_read_stage(pnode, *cnode, st.min_stencil_span, st.is_gpu);
    const StageScheduleSpec *read_st =
        reuse_stage >= 0 ? find_stage_spec(*anchor_spec, (anchor_node == cnode) ? reuse_stage : 0) :
                           nullptr;
    if (read_st == nullptr) {
        decide_subspace_table_hoisting(cursor, st, pnode, pspec);
        return;
    }
    const std::string at_var = find_stage_staging_anchor_var(*anchor_node, ctx.trace, *read_st, st.is_gpu);
    if (at_var.empty() ||
        (!st.is_gpu && pspec.placement == PlacementKind::ComputeAt &&
         pspec.compute_at_func == anchor_node->name && pspec.compute_at_var == at_var)) {
        return;
    }
    const auto loop_fp = compute_loop_footprint(*anchor_node, ctx.trace, *read_st, at_var);
    if (!loop_fp.has_value()) {
        return;
    }
    const std::vector<int64_t> pbox =
        compute_exact_producer_box_extents(ctx.dag, pnode, *anchor_node, loop_fp->pure_box);
    const uint64_t box_bytes = compute_box_bytes(pnode, pbox);
    if (box_bytes == 0 || box_bytes > st.edge_cap) {
        return;
    }

    StagingSpec wrap = build_edge_staging_spec(
        ctx, pnode, pspec.placement, *anchor_node, *anchor_spec, {cnode->name}, at_var,
        pbox, box_bytes, st.is_gpu ? MemoryType::GPUShared : MemoryType::Stack);
    const bool is_async = (wrap.memory_type == MemoryType::GPUSharedAsync);
    cursor.emit(
        "StageOperand:EdgeOperand", pnode, cnode->subgraph_id,
        tier_staging_delta_ns(ctx, box_bytes, 3.0),
        "staged reused " + format_bytes(static_cast<double>(box_bytes)) + " operand tile in " +
            (is_async  ? std::string("GPUSharedAsync") :
             st.is_gpu ? std::string("GPUShared") :
                         std::string("Stack")) +
            " via .in(" + cnode->name + ") at " + anchor_node->name + "." + at_var,
        {AddStagingOp{pnode.topo_index, std::move(wrap)}}, /*clear_compute_with=*/false,
        ScheduleLock::Placement | ScheduleLock::Storage, {pnode.name, cnode->name});
    ++st.edge_staged_count;
}

int floor_pow2_int(int v) {
    if (v <= 1) {
        return 1;
    }
    int p = 1;
    while ((p << 1) <= v && p < (1 << 29)) {
        p <<= 1;
    }
    return p;
}

void decide_transpose_tile_staging(const DecisionCursor &cursor,
                                   const ResidencyWalkState &st,
                                   const FuncNode &node,
                                   const FuncScheduleSpec &orig) {
    const TacticContext &ctx = cursor.ctx;
    if ((ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
        is_extern_func(node) || node.is_wrapper || num_func_stages(node) != 1 ||
        node.stages.size() != 1 || !node.stages[0].is_pure || !node.stages[0].rvars.empty() ||
        node.root_bounds.size() < 2 || orig.placement != PlacementKind::ComputeRoot ||
        orig.has_lock(ScheduleLock::Stages) || orig.has_lock(ScheduleLock::SplitFactors)) {
        return;
    }

    const EdgeFootprint *crossed_ef = nullptr;
    const FuncNode *pnode = nullptr;
    const FuncScheduleSpec *pspec = nullptr;
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (ef.consumer_stage != 0 || ef.has_data_dependent_gather ||
            !ef.relation.has_crossed_stride1()) {
            continue;
        }
        const FuncNode *cand_p = ctx.dag.find_node(ef.producer_name);
        const FuncScheduleSpec *cand_ps = cand_p ? cursor.base.find_func(cand_p->name) : nullptr;
        if (!cand_p || !cand_ps || is_extern_func(*cand_p) ||
            cand_ps->has_lock(ScheduleLock::Placement) ||
            cand_ps->has_lock(ScheduleLock::Storage) ||
            has_staging(*cand_ps, StagingKind::WrapEdge)) {
            continue;
        }
        const bool valid_src =
            (cand_ps->placement == PlacementKind::ComputeRoot ||
             cand_ps->placement == PlacementKind::ComputeInline ||
             (cand_p->is_wrapper && cand_p->producers.empty()));
        if (!valid_src) {
            continue;
        }
        crossed_ef = &ef;
        pnode = cand_p;
        pspec = cand_ps;
        break;
    }
    if (!crossed_ef || !pnode || !pspec) {
        return;
    }

    const int cross_dim = crossed_ef->relation.dims[0].var_ordinal;
    if (cross_dim < 1 || static_cast<size_t>(cross_dim) >= node.root_bounds.size()) {
        return;
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const int nat_vec = (std::max)(2, natural_vector_lanes(node, hw));
    const int cache_line_bytes = (std::max)(32, hw.cache_hierarchy.cache_line_bytes);
    const uint64_t tier_cap = st.is_gpu ? st.shared_budget : st.stack_budget;
    const double max_sq_d = std::sqrt(
        static_cast<double>((std::max<uint64_t>)(16, tier_cap / static_cast<uint64_t>(2 * elem_bytes))));
    int max_tile = floor_pow2_int((std::max)(nat_vec, static_cast<int>(max_sq_d)));
    if (st.is_gpu) {
        const int max_wg = (std::max)(64, ctx.hw_model.caps.max_gpu_workgroup_threads);
        while (max_tile > 8 && max_tile * max_tile > max_wg) {
            max_tile >>= 1;
        }
        max_tile = (std::min)(max_tile, 32);
    } else {
        max_tile = (std::min)(max_tile, 64);
    }
    const int lo_tile = st.is_gpu ? (std::min)(8, max_tile) : next_power_of_two_int(nat_vec);
    const int line_tile = next_power_of_two_int((std::max)(1, cache_line_bytes / elem_bytes));
    const int sq_t = std::clamp(line_tile, lo_tile, (std::max)(lo_tile, max_tile));

    // Determine the two consumer axes `(dim_a, dim_b)` to tile into `T x T` (`dim_a = 0`,
    // `dim_b = cross_dim` for standard `out(x, y) = in(y, x)` / `out(x, y, c) = in(y, x, c)`;
    // when `dim 0` is a tiny interleaved channel `c < nat_vec` in `out(c, x, y) = in(x, y, c)`,
    // keep `c` unrolled innermost and tile `(cross_dim, other_spatial_dim)`).
    const int64_t ext0 = node.root_bounds[0].extent_est;
    const int64_t ext_cross = node.root_bounds[static_cast<size_t>(cross_dim)].extent_est;
    if (ext_cross < (st.is_gpu ? 8 : nat_vec)) {
        return;
    }

    StageScheduleSpec tst;
    tst.stage_index = 0;
    std::string tile_anchor_var;
    int tx_used = sq_t;
    int ty_used = sq_t;
    int gpu_bx = sq_t;
    int gpu_by = sq_t;

    const bool small_channel_d0 =
        (ext0 >= 1 && ext0 < nat_vec && node.root_bounds[0].is_constant &&
         node.root_bounds.size() >= 3);

    if (!small_channel_d0) {
        if (ext0 < (st.is_gpu ? 8 : nat_vec)) {
            return;
        }
        tx_used = (std::min)(sq_t, floor_pow2_int(static_cast<int>((std::min<int64_t>)(ext0, 1024))));
        ty_used = (std::min)(sq_t, floor_pow2_int(static_cast<int>((std::min<int64_t>)(ext_cross, 1024))));
        if (!st.is_gpu && tx_used < nat_vec) {
            tx_used = nat_vec;
        }
        if (ty_used < 4) {
            return;
        }

        const std::string &var_x = node.root_bounds[0].var;
        const std::string &var_y = node.root_bounds[static_cast<size_t>(cross_dim)].var;

        if (!st.is_gpu) {
            if (tx_used > nat_vec) {
                tst.splits.push_back(
                    {var_x, "pg_tr_xo", "pg_tr_xt", tx_used, TailStrategy::GuardWithIf, false});
                tst.splits.push_back(
                    {"pg_tr_xt", "pg_tr_xti", "pg_tr_xi", nat_vec, TailStrategy::GuardWithIf, false});
                tst.reorder_vars = {"pg_tr_xi", "pg_tr_xti"};
            } else {
                tst.splits.push_back(
                    {var_x, "pg_tr_xo", "pg_tr_xi", tx_used, TailStrategy::GuardWithIf, false});
                tst.reorder_vars = {"pg_tr_xi"};
            }
            tst.bindings.push_back({"pg_tr_xi", LoopAnnotation::Vectorize, false});
            tst.splits.push_back(
                {var_y, "pg_tr_yo", "pg_tr_yi", ty_used, TailStrategy::GuardWithIf, false});
            tst.reorder_vars.push_back("pg_tr_yi");

            std::vector<std::string> non_unit_outer = {"pg_tr_xo", "pg_tr_yo"};
            std::vector<std::string> unit_outer;
            for (size_t d = 1; d < node.root_bounds.size(); ++d) {
                if (static_cast<int>(d) == cross_dim) {
                    continue;
                }
                if (node.root_bounds[d].extent_est > 1) {
                    non_unit_outer.push_back(node.root_bounds[d].var);
                } else {
                    unit_outer.push_back(node.root_bounds[d].var);
                }
            }
            for (const std::string &ov : non_unit_outer) {
                tst.reorder_vars.push_back(ov);
            }
            for (const std::string &uv : unit_outer) {
                tst.reorder_vars.push_back(uv);
            }
            std::string cur_par = non_unit_outer[0];
            for (size_t k = 1; k < non_unit_outer.size(); ++k) {
                const std::string fn =
                    (k + 1 == non_unit_outer.size()) ? "pg_tr_par" : ("pg_tr_p" + std::to_string(k));
                tst.fuses.push_back({cur_par, non_unit_outer[k], fn});
                cur_par = fn;
            }
            tile_anchor_var = cur_par;
            if (ctx.hw_model.caps.supports_cpu_threads) {
                tst.bindings.push_back({tile_anchor_var, LoopAnnotation::Parallel, false});
            }
        } else {
            gpu_bx = tx_used;
            gpu_by = ty_used;
            tst.splits.push_back(
                {var_x, "pg_tr_xo", "pg_tr_xi", tx_used, TailStrategy::GuardWithIf, false});
            tst.splits.push_back(
                {var_y, "pg_tr_yo", "pg_tr_yi", ty_used, TailStrategy::GuardWithIf, false});
            tst.reorder_vars = {"pg_tr_xi", "pg_tr_yi"};
            tst.bindings.push_back({"pg_tr_xi", LoopAnnotation::GPUThread, false});
            tst.bindings.push_back({"pg_tr_yi", LoopAnnotation::GPUThread, false});

            std::vector<std::string> extra_dims;
            for (size_t d = 1; d < node.root_bounds.size(); ++d) {
                if (static_cast<int>(d) != cross_dim) {
                    extra_dims.push_back(node.root_bounds[d].var);
                }
            }
            tst.reorder_vars.push_back("pg_tr_xo");
            tst.reorder_vars.push_back("pg_tr_yo");
            for (const std::string &ev : extra_dims) {
                tst.reorder_vars.push_back(ev);
            }
            tst.bindings.push_back({"pg_tr_xo", LoopAnnotation::GPUBlock, false});
            if (extra_dims.size() <= 1) {
                tst.bindings.push_back({"pg_tr_yo", LoopAnnotation::GPUBlock, false});
                if (extra_dims.size() == 1) {
                    tst.bindings.push_back({extra_dims[0], LoopAnnotation::GPUBlock, false});
                }
            } else {
                tst.bindings.push_back({"pg_tr_yo", LoopAnnotation::GPUBlock, false});
                std::string cur_b = extra_dims[0];
                for (size_t k = 1; k < extra_dims.size(); ++k) {
                    const std::string fn =
                        (k + 1 == extra_dims.size()) ? "pg_tr_bz" : ("pg_tr_b" + std::to_string(k));
                    tst.fuses.push_back({cur_b, extra_dims[k], fn});
                    cur_b = fn;
                }
                tst.bindings.push_back({cur_b, LoopAnnotation::GPUBlock, false});
            }
            tile_anchor_var = "pg_tr_xo";
        }
    } else {
        // Interleaved channel transpose `out(c, x, y) = in(x, y, c)` (`c` small constant `< nat_vec`):
        // find a second spatial consumer dimension `other_dim != 0, cross_dim`.
        int other_dim = -1;
        for (size_t d = 1; d < node.root_bounds.size(); ++d) {
            if (static_cast<int>(d) != cross_dim && node.root_bounds[d].extent_est >= 4) {
                other_dim = static_cast<int>(d);
                break;
            }
        }
        if (other_dim < 0) {
            return;
        }
        const int64_t ext_other = node.root_bounds[static_cast<size_t>(other_dim)].extent_est;
        const int max_sub_t = floor_pow2_int((std::max)(nat_vec,
                                                        static_cast<int>(std::sqrt(static_cast<double>(
                                                            (std::max<uint64_t>)(16, tier_cap / static_cast<uint64_t>(2 * elem_bytes * ext0)))))));
        tx_used = (std::min)({sq_t, max_sub_t,
                              floor_pow2_int(static_cast<int>((std::min<int64_t>)(ext_cross, 1024)))});
        ty_used = (std::min)({sq_t, max_sub_t,
                              floor_pow2_int(static_cast<int>((std::min<int64_t>)(ext_other, 1024)))});
        if (!st.is_gpu && tx_used < nat_vec) {
            tx_used = nat_vec;
        }
        if (ty_used < 2) {
            return;
        }

        const std::string &var_c = node.root_bounds[0].var;
        const std::string &var_x = node.root_bounds[static_cast<size_t>(cross_dim)].var;
        const std::string &var_y = node.root_bounds[static_cast<size_t>(other_dim)].var;

        if (!st.is_gpu) {
            if (tx_used > nat_vec) {
                tst.splits.push_back(
                    {var_x, "pg_tr_xo", "pg_tr_xt", tx_used, TailStrategy::GuardWithIf, false});
                tst.splits.push_back(
                    {"pg_tr_xt", "pg_tr_xti", "pg_tr_xi", nat_vec, TailStrategy::GuardWithIf, false});
                tst.reorder_vars = {"pg_tr_xi", var_c, "pg_tr_xti"};
            } else {
                tst.splits.push_back(
                    {var_x, "pg_tr_xo", "pg_tr_xi", tx_used, TailStrategy::GuardWithIf, false});
                tst.reorder_vars = {"pg_tr_xi", var_c};
            }
            tst.bindings.push_back({"pg_tr_xi", LoopAnnotation::Vectorize, false});
            if (ext0 >= 2) {
                tst.bindings.push_back({var_c, LoopAnnotation::Unroll, false});
            }
            tst.splits.push_back(
                {var_y, "pg_tr_yo", "pg_tr_yi", ty_used, TailStrategy::GuardWithIf, false});
            tst.reorder_vars.push_back("pg_tr_yi");

            std::vector<std::string> non_unit_outer = {"pg_tr_xo", "pg_tr_yo"};
            std::vector<std::string> unit_outer;
            for (size_t d = 1; d < node.root_bounds.size(); ++d) {
                if (static_cast<int>(d) == cross_dim || static_cast<int>(d) == other_dim) {
                    continue;
                }
                if (node.root_bounds[d].extent_est > 1) {
                    non_unit_outer.push_back(node.root_bounds[d].var);
                } else {
                    unit_outer.push_back(node.root_bounds[d].var);
                }
            }
            for (const std::string &ov : non_unit_outer) {
                tst.reorder_vars.push_back(ov);
            }
            for (const std::string &uv : unit_outer) {
                tst.reorder_vars.push_back(uv);
            }
            std::string cur_par = non_unit_outer[0];
            for (size_t k = 1; k < non_unit_outer.size(); ++k) {
                const std::string fn =
                    (k + 1 == non_unit_outer.size()) ? "pg_tr_par" : ("pg_tr_p" + std::to_string(k));
                tst.fuses.push_back({cur_par, non_unit_outer[k], fn});
                cur_par = fn;
            }
            tile_anchor_var = cur_par;
            if (ctx.hw_model.caps.supports_cpu_threads) {
                tst.bindings.push_back({tile_anchor_var, LoopAnnotation::Parallel, false});
            }
        } else {
            gpu_bx = (std::min)(tx_used, 32);
            gpu_by = (std::min)(ty_used, (std::max)(2, ctx.hw_model.caps.max_gpu_workgroup_threads / gpu_bx));
            tx_used = gpu_bx;
            ty_used = gpu_by;
            tst.splits.push_back(
                {var_x, "pg_tr_xo", "pg_tr_xi", tx_used, TailStrategy::GuardWithIf, false});
            tst.splits.push_back(
                {var_y, "pg_tr_yo", "pg_tr_yi", ty_used, TailStrategy::GuardWithIf, false});
            tst.reorder_vars = {var_c, "pg_tr_xi", "pg_tr_yi", "pg_tr_xo", "pg_tr_yo"};
            if (ext0 >= 2) {
                tst.bindings.push_back({var_c, LoopAnnotation::Unroll, false});
            }
            tst.bindings.push_back({"pg_tr_xi", LoopAnnotation::GPUThread, false});
            tst.bindings.push_back({"pg_tr_yi", LoopAnnotation::GPUThread, false});
            tst.bindings.push_back({"pg_tr_xo", LoopAnnotation::GPUBlock, false});

            std::vector<std::string> extra_dims;
            for (size_t d = 1; d < node.root_bounds.size(); ++d) {
                if (static_cast<int>(d) != cross_dim && static_cast<int>(d) != other_dim) {
                    extra_dims.push_back(node.root_bounds[d].var);
                }
            }
            for (const std::string &ev : extra_dims) {
                tst.reorder_vars.push_back(ev);
            }
            tst.bindings.push_back({"pg_tr_yo", LoopAnnotation::GPUBlock, false});
            if (extra_dims.size() == 1) {
                tst.bindings.push_back({extra_dims[0], LoopAnnotation::GPUBlock, false});
            } else if (extra_dims.size() > 1) {
                std::string cur_b = extra_dims[0];
                for (size_t k = 1; k < extra_dims.size(); ++k) {
                    const std::string fn =
                        (k + 1 == extra_dims.size()) ? "pg_tr_bz" : ("pg_tr_b" + std::to_string(k));
                    tst.fuses.push_back({cur_b, extra_dims[k], fn});
                    cur_b = fn;
                }
                tst.bindings.push_back({cur_b, LoopAnnotation::GPUBlock, false});
            }
            tile_anchor_var = "pg_tr_xo";
        }
    }

    const auto loop_fp = compute_loop_footprint(node, ctx.trace, tst, tile_anchor_var);
    if (!loop_fp.has_value()) {
        return;
    }
    const std::vector<int64_t> pbox =
        compute_exact_producer_box_extents(ctx.dag, *pnode, node, loop_fp->pure_box);
    const uint64_t box_bytes = compute_box_bytes(*pnode, pbox);
    if (box_bytes == 0 || box_bytes > tier_cap) {
        return;
    }

    FuncScheduleSpec node_scratch = orig;
    node_scratch.stages[0] = tst;
    node_scratch.tile_x = tx_used;
    node_scratch.tile_y = ty_used;

    StagingSpec wrap = build_edge_staging_spec(
        ctx, *pnode, pspec->placement, node, node_scratch, {node.name}, tile_anchor_var, pbox,
        box_bytes, st.is_gpu ? MemoryType::GPUShared : MemoryType::Stack,
        /*adapt_gpu_threads=*/st.is_gpu, /*override_gpu_bx=*/gpu_bx, /*override_gpu_by=*/gpu_by);
    if (wrap.align_modulus <= 0) {
        const int raw_align = compute_coprime_stride_modulus(
            *pnode, pbox, /*is_gpu_shared=*/st.is_gpu, (std::max)(1, wrap.vec_lanes),
            hw, ctx.tuning.grammar);
        if (raw_align > 1) {
            wrap.align_modulus = raw_align;
        }
    }
    if (!st.is_gpu) {
        attach_stack_wrapper_bounds(*pnode, pbox, wrap);
    }

    const double strided_gain =
        -(1.0 - 1.0 / (std::max)(1.15, ctx.hw_model.costs.strided_simd_penalty)) *
            stage_est_ns(ctx, node) +
        tier_staging_delta_ns(ctx, box_bytes, 3.0);
    std::vector<EditOp> edits{
        SetStagePlanOp{node.topo_index, std::move(tst), tx_used, ty_used},
        SetNeverPartitionOp{node.topo_index, true},
        AddStagingOp{pnode->topo_index, std::move(wrap), /*replace_matching=*/true}};
    cursor.emit(
        "StageOperand:TransposeTile", node, node.subgraph_id, strided_gain,
        "tiled crossed-stride transpose " + node.name + " into " + std::to_string(tx_used) + "x" +
            std::to_string(ty_used) + " tiles and staged " + pnode->name + " in " +
            (st.is_gpu ? std::string("GPUShared") : std::string("Stack")) + " with unit-stride IO",
        std::move(edits), /*clear_compute_with=*/true,
        ScheduleLock::Storage | ScheduleLock::Stages, {node.name, pnode->name});
}

void emit_coupled_rvar_cone_edits(const DecisionCursor &cursor,
                                  const ResidencyWalkState &st,
                                  const FuncNode &pnode,
                                  const FuncNode &cnode,
                                  const std::string &rvar_loop,
                                  const std::vector<int64_t> &pbox,
                                  uint64_t slice_bytes,
                                  std::vector<EditOp> cone_edits,
                                  std::set<std::string> cone_mutated) {
    const TacticContext &ctx = cursor.ctx;
    uint64_t cone_bytes = slice_bytes;
    struct ConeWorkItem {
        int idx;
        std::vector<int64_t> box;
        uint64_t materialized_bytes;
    };
    std::vector<ConeWorkItem> worklist = {{pnode.topo_index, pbox, slice_bytes}};
    std::set<int> visited = {pnode.topo_index};
    bool added_upstream = false;
    int materialized_upstream_count = 0;

    while (!worklist.empty()) {
        const ConeWorkItem cur = worklist.back();
        worklist.pop_back();
        const FuncNode &cur_n = ctx.dag.nodes[static_cast<size_t>(cur.idx)];
        for (const std::string &up_name : cur_n.producers) {
            const FuncNode *up_n = ctx.dag.find_node(up_name);
            if (!up_n || up_n->is_output || is_extern_func(*up_n) ||
                (up_n->is_wrapper && up_n->producers.empty()) ||
                up_n->consumers.size() != 1 || !visited.insert(up_n->topo_index).second) {
                continue;
            }
            const FuncScheduleSpec *up_spec = cursor.base.find_func(up_name);
            if (!up_spec || up_spec->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            const std::vector<int64_t> up_box =
                compute_exact_producer_box_extents(ctx.dag, *up_n, cur_n, cur.box);
            if (is_zero_alu_alias(ctx.dag, *up_n) && can_inline_func(*up_n)) {
                if (up_spec->placement != PlacementKind::ComputeInline) {
                    cone_edits.push_back(PlaceInlineOp{up_n->topo_index});
                    cone_mutated.insert(up_name);
                    added_upstream = true;
                }
                worklist.push_back({up_n->topo_index, up_box, cur.materialized_bytes});
                continue;
            }
            if (up_spec->placement == PlacementKind::ComputeInline) {
                const int64_t up_area = max_outgoing_stencil_span(ctx.dag, *up_n, 0) *
                                        max_outgoing_stencil_span(ctx.dag, *up_n, 1) *
                                        max_outgoing_stencil_span(ctx.dag, *up_n, 2);
                const bool stage_inlined_boundary =
                    !st.is_gpu &&
                    (up_n->has_boundary_clamp_select ||
                     up_area >= ctx.tuning.tactics.multi_consumer_stencil_min_area) &&
                    !up_n->producers.empty();
                if (!stage_inlined_boundary) {
                    worklist.push_back({up_n->topo_index, up_box, cur.materialized_bytes});
                    continue;
                }
            } else if (up_spec->placement != PlacementKind::ComputeRoot) {
                continue;
            }
            const uint64_t up_bytes = compute_box_bytes(*up_n, up_box);
            const bool fits_tier =
                (up_bytes > 0) &&
                (st.is_gpu ? (cur.materialized_bytes + up_bytes <= st.rvar_tier_budget) :
                             (cone_bytes + up_bytes <= st.rvar_tier_budget));
            if (!fits_tier) {
                continue;
            }

            const MemoryType up_mem =
                st.is_gpu ? MemoryType::GPUShared :
                            (up_bytes <= st.stack_budget ? MemoryType::Stack : MemoryType::Auto);
            cone_edits.push_back(make_compute_at_op(
                up_n->topo_index, cnode.name, rvar_loop, up_mem, /*hoist_storage=*/false,
                /*retile_after=*/!st.is_gpu, /*retile_gpu_shared=*/st.is_gpu,
                FusionDepth::OuterTileComputeAt, up_box));

            cone_bytes = st.is_gpu ? (std::max)(cone_bytes, cur.materialized_bytes + up_bytes) :
                                     (cone_bytes + up_bytes);
            cone_mutated.insert(up_name);
            added_upstream = true;
            ++materialized_upstream_count;
            if (st.is_gpu && materialized_upstream_count == 1) {
                cursor.emit(
                    "StageOperand:CoupledRVarCone", pnode, cnode.subgraph_id,
                    tier_staging_delta_ns(ctx, cone_bytes, 4.0) +
                        materialization_delta_ns(ctx, up_n->estimated_root_bytes, 0.5),
                    "fused immediate coupled RVar producer (" +
                        format_bytes(static_cast<double>(cone_bytes)) + " slice) at " +
                        cnode.name + "." + rvar_loop + " in GPUShared",
                    cone_edits, /*clear_compute_with=*/false,
                    ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
                    cone_mutated);
            }
            worklist.push_back({up_n->topo_index, up_box, up_bytes});
        }
    }
    if (added_upstream) {
        cursor.emit(
            "StageOperand:CoupledRVarCone", pnode, cnode.subgraph_id,
            tier_staging_delta_ns(ctx, cone_bytes, 4.0) +
                materialization_delta_ns(ctx, pnode.estimated_root_bytes, 0.75),
            "fused coupled RVar producer cone (" + format_bytes(static_cast<double>(cone_bytes)) +
                " total slice) at " + cnode.name + "." + rvar_loop + " in " +
                (st.is_gpu ? std::string("GPUShared") : std::string("Stack")),
            std::move(cone_edits), /*clear_compute_with=*/false,
            ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
            std::move(cone_mutated));
    }
}

bool emit_rvar_slice_for_loop(const DecisionCursor &cursor,
                              const ResidencyWalkState &st,
                              const FuncNode &pnode,
                              const FuncScheduleSpec &pspec,
                              const FuncNode &cnode,
                              const FuncScheduleSpec &cspec,
                              const StageScheduleSpec &cst,
                              const std::string &rvar_loop,
                              bool is_raw_wrapper,
                              bool direct_rvar_edge) {
    const TacticContext &ctx = cursor.ctx;
    if (!is_raw_wrapper && pspec.placement == PlacementKind::ComputeAt &&
        pspec.compute_at_func == cnode.name && pspec.compute_at_var == rvar_loop) {
        return false;
    }
    const auto lfp = compute_loop_footprint(cnode, ctx.trace, cst, rvar_loop);
    if (!lfp.has_value()) {
        return false;
    }
    std::vector<int64_t> c_box = lfp->pure_box;
    if (cspec.placement == PlacementKind::ComputeAt && !cspec.bound_extents.empty()) {
        for (size_t d = 0; d < cnode.root_bounds.size() && d < c_box.size(); ++d) {
            for (const BoundExtentSpec &be : cspec.bound_extents) {
                if (be.dim_var == cnode.root_bounds[d].var && be.extent >= 1) {
                    c_box[d] = (std::min)(c_box[d], static_cast<int64_t>(be.extent));
                    break;
                }
            }
        }
    }
    const std::vector<int64_t> pbox =
        compute_exact_producer_box_extents(ctx.dag, pnode, cnode, c_box, &lfp->rvar_slices);
    const uint64_t slice_bytes = compute_box_bytes(pnode, pbox);
    if (slice_bytes == 0 || slice_bytes > st.rvar_tier_budget) {
        return false;
    }
    if (!direct_rvar_edge) {
        const uint64_t full_bytes = compute_box_bytes(
            pnode, compute_exact_producer_box_extents(ctx.dag, pnode, cnode, c_box));
        if (slice_bytes >= full_bytes) {
            return false;
        }
    }

    const MemoryType mem =
        st.is_gpu ? MemoryType::GPUShared :
                    (slice_bytes <= st.stack_budget ? MemoryType::Stack : MemoryType::Auto);
    if (is_raw_wrapper) {
        if (!st.is_gpu && slice_bytes > st.stack_budget) {
            return false;
        }
        StagingSpec wrap = build_edge_staging_spec(
            ctx, pnode, pspec.placement, cnode, cspec, {cnode.name}, rvar_loop, pbox, slice_bytes, mem);
        const bool is_async = (wrap.memory_type == MemoryType::GPUSharedAsync);
        cursor.emit(
            "StageOperand:RVarSlice", pnode, cnode.subgraph_id,
            tier_staging_delta_ns(ctx, slice_bytes, 4.0),
            "staged " + format_bytes(static_cast<double>(slice_bytes)) + " RVar input panel in " +
                (is_async  ? std::string("GPUSharedAsync") :
                 st.is_gpu ? std::string("GPUShared") :
                             std::string("Stack")) +
                " at " + cnode.name + "." + rvar_loop,
            {AddStagingOp{pnode.topo_index, std::move(wrap)}}, /*clear_compute_with=*/false,
            ScheduleLock::Placement | ScheduleLock::Storage, {pnode.name, cnode.name});
        return true;
    }

    if (!nothing_anchored_to(cursor.base, pnode.name)) {
        return false;
    }
    PlaceComputeAtOp place_op = make_compute_at_op(
        pnode.topo_index, cnode.name, rvar_loop, mem, /*hoist_storage=*/false,
        /*retile_after=*/!st.is_gpu, /*retile_gpu_shared=*/st.is_gpu,
        FusionDepth::OuterTileComputeAt, pbox);
    place_op.clear_bound_extents = !direct_rvar_edge;
    std::vector<EditOp> edits{std::move(place_op)};
    if (direct_rvar_edge && !pspec.has_lock(ScheduleLock::Storage)) {
        edits.push_back(make_bounds_op(
            pnode.topo_index,
            make_sliced_extents(pnode, pbox, ctx.tuning.tactics.rvar_slice_max_bound_extent)));
    }

    const std::set<std::string> base_mut{pnode.name, cnode.name};
    cursor.emit(
        "StageOperand:RVarSlice", pnode, cnode.subgraph_id,
        tier_staging_delta_ns(ctx, slice_bytes, 3.0) +
            materialization_delta_ns(ctx, pnode.estimated_root_bytes, 0.5),
        "fused RVar-bound producer (" + format_bytes(static_cast<double>(slice_bytes)) +
            " slice) at " + cnode.name + "." + rvar_loop + " in " +
            (st.is_gpu ? std::string("GPUShared") : std::string("Stack")),
        edits, /*clear_compute_with=*/false,
        ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages, base_mut);

    emit_coupled_rvar_cone_edits(cursor, st, pnode, cnode, rvar_loop, pbox, slice_bytes,
                                 std::move(edits), base_mut);
    return true;
}

void decide_rvar_slice_staging(const DecisionCursor &cursor,
                               ResidencyWalkState &st,
                               const FuncNode &pnode,
                               const FuncScheduleSpec &pspec) {
    const TacticContext &ctx = cursor.ctx;
    if (st.rvar_slice_count >= ctx.tuning.tactics.rvar_slice_max_producers ||
        pnode.is_output || pnode.consumers.empty() || pspec.has_lock(ScheduleLock::Placement)) {
        return;
    }
    const bool is_raw_wrapper = pnode.is_wrapper && pnode.producers.empty();
    if ((!is_raw_wrapper &&
         (pspec.placement == PlacementKind::ComputeInline ||
          pspec.placement == PlacementKind::StoreAtComputeAt)) ||
        (is_raw_wrapper && has_staging(pspec, StagingKind::WrapEdge))) {
        return;
    }

    const auto read_sites = collect_effective_read_sites(ctx.dag, cursor.base, pnode.topo_index);
    int target_cidx = -1;
    int target_stage = -1;
    for (const auto &[c_idx, c_st] : read_sites) {
        if (target_cidx < 0) {
            target_cidx = c_idx;
        } else if (target_cidx != c_idx) {
            target_cidx = -1;
            break;
        }
        if (c_st >= 1 && target_stage < 0) {
            target_stage = c_st;
        }
    }
    if (target_cidx < 0 || static_cast<size_t>(target_cidx) >= ctx.dag.nodes.size()) {
        return;
    }
    const FuncNode &cnode = ctx.dag.nodes[static_cast<size_t>(target_cidx)];
    if (ctx.target_subgraph_id >= 0 &&
        cnode.subgraph_id != ctx.target_subgraph_id &&
        pnode.subgraph_id != ctx.target_subgraph_id) {
        return;
    }
    const FuncScheduleSpec *cspec = cursor.base.find_func(cnode.name);
    if (!cspec || cspec->placement == PlacementKind::ComputeInline) {
        return;
    }

    bool direct_rvar_edge = false;
    bool has_coupled_stencil_rvar = false;
    for (const EdgeFootprint &ef : cnode.incoming_edges) {
        if (ef.producer_name != pnode.name || ef.consumer_stage < 1) {
            continue;
        }
        const int n_pure = std::clamp(ef.relation.consumer_pure_dims, 0, 30);
        const uint32_t pure_mask = n_pure > 0 ? ((uint32_t{1} << n_pure) - 1u) : 0u;
        for (const DimRelation &dr : ef.relation.dims) {
            if (dr.depends_on_rvar && (dr.var_dep_mask & pure_mask) != 0u) {
                has_coupled_stencil_rvar = true;
            }
        }
        if (ef.binds_rvar_to_pure_dim) {
            target_stage = ef.consumer_stage;
            direct_rvar_edge = true;
            break;
        }
    }
    if (target_stage < 1 || (!direct_rvar_edge && has_coupled_stencil_rvar)) {
        return;
    }
    if (!direct_rvar_edge) {
        const StageAnalysis *csa = find_stage_analysis(cnode, target_stage);
        if (!csa || csa->rvars.empty()) {
            return;
        }
    }
    const StageScheduleSpec *cst = find_stage_spec(*cspec, target_stage);
    if (cst == nullptr) {
        return;
    }
    const SimulatedStage sim = simulate_stage_loops(cnode, ctx.trace, *cst);
    if (!sim.valid) {
        return;
    }

    std::vector<std::string> candidate_rvars;
    if (const std::string outer_rv = find_serial_rvar_loop(cnode, ctx.trace, *cst, /*from_outer=*/true);
        !outer_rv.empty()) {
        candidate_rvars.push_back(outer_rv);
    }
    if (st.is_gpu) {
        if (const std::string inner_rv = find_serial_rvar_loop(cnode, ctx.trace, *cst, /*from_outer=*/false);
            !inner_rv.empty() && (candidate_rvars.empty() || candidate_rvars.front() != inner_rv)) {
            candidate_rvars.push_back(inner_rv);
        }
    }
    bool any_emitted = false;
    for (const std::string &rvar_loop : candidate_rvars) {
        any_emitted |= emit_rvar_slice_for_loop(
            cursor, st, pnode, pspec, cnode, *cspec, *cst, rvar_loop, is_raw_wrapper, direct_rvar_edge);
    }
    if (any_emitted) {
        ++st.rvar_slice_count;
    }
}

void decide_external_gather_staging(const DecisionCursor &cursor,
                                    ResidencyWalkState &st,
                                    const FuncNode &pnode,
                                    const FuncScheduleSpec &pspec) {
    const TacticContext &ctx = cursor.ctx;
    if (st.ext_gather_count >= ctx.tuning.tactics.external_gather_max_producers ||
        pnode.is_output || pnode.consumers.empty() ||
        pspec.placement != PlacementKind::ComputeRoot ||
        pspec.has_lock(ScheduleLock::Placement) || has_staging(pspec, StagingKind::WrapEdge)) {
        return;
    }
    for (const std::string &cname : pnode.consumers) {
        const FuncNode *cnode = ctx.dag.find_node(cname);
        if (!cnode || (ctx.target_subgraph_id >= 0 &&
                       cnode->subgraph_id != ctx.target_subgraph_id &&
                       pnode.subgraph_id != ctx.target_subgraph_id)) {
            continue;
        }
        const FuncScheduleSpec *cspec = cursor.base.find_func(cnode->name);
        if (!cspec || cspec->placement != PlacementKind::ComputeRoot || cspec->stages.empty()) {
            continue;
        }
        bool coarse_or_gather = false;
        std::set<int> read_stages;
        for (const EdgeFootprint &ef : cnode->incoming_edges) {
            if (ef.producer_name != pnode.name) {
                continue;
            }
            read_stages.insert(ef.consumer_stage);
            if ((ef.is_upsample &&
                 ef.decimation_factor >= ctx.tuning.tactics.external_gather_min_upsample_factor) ||
                (ef.has_data_dependent_gather && ef.call_site_count >= 2)) {
                coarse_or_gather = true;
            }
        }
        if (!coarse_or_gather || read_stages.size() != 1) {
            continue;
        }
        const StageScheduleSpec *cst = find_stage_spec(*cspec, *read_stages.begin());
        if (cst == nullptr) {
            continue;
        }
        const SimulatedStage sim = simulate_stage_loops(*cnode, ctx.trace, *cst);
        const std::string anchor_var = find_simulated_loop(
            sim, st.is_gpu ? LoopAnnotation::GPUBlock : LoopAnnotation::Parallel,
            /*from_outer=*/!st.is_gpu);
        if (anchor_var.empty()) {
            continue;
        }
        const auto lfp = compute_loop_footprint(*cnode, ctx.trace, *cst, anchor_var);
        if (!lfp.has_value()) {
            continue;
        }
        const std::vector<int64_t> pbox =
            compute_exact_producer_box_extents(ctx.dag, pnode, *cnode, lfp->pure_box);
        const uint64_t box_bytes = compute_box_bytes(pnode, pbox);
        if (box_bytes == 0 || box_bytes > st.ext_gather_cap) {
            continue;
        }

        StagingSpec wrap = build_edge_staging_spec(
            ctx, pnode, pspec.placement, *cnode, *cspec, {cnode->name}, anchor_var, pbox, box_bytes,
            st.is_gpu ? MemoryType::GPUShared : MemoryType::Stack, /*adapt_gpu_threads=*/false);
        cursor.emit(
            "StageOperand:ExternalGather", pnode, cnode->subgraph_id,
            tier_staging_delta_ns(ctx, box_bytes, 3.0),
            "staged coarse/gathered " + format_bytes(static_cast<double>(box_bytes)) +
                " external brick in " + (st.is_gpu ? std::string("GPUShared") : std::string("Stack")) +
                " via .in(" + cnode->name + ") at " + cnode->name + "." + anchor_var,
            {AddStagingOp{pnode.topo_index, std::move(wrap)}}, /*clear_compute_with=*/false,
            ScheduleLock::Placement | ScheduleLock::Storage, {pnode.name, cnode->name});
        ++st.ext_gather_count;
        break;
    }
}

void decide_double_stage_register(const DecisionCursor &cursor,
                                  const FuncNode &node,
                                  const FuncScheduleSpec &orig) {
    const TacticContext &ctx = cursor.ctx;
    if (!ctx.hw_model.caps.is_gpu ||
        (ctx.target_subgraph_id >= 0 && node.subgraph_id != ctx.target_subgraph_id) ||
        orig.has_lock(ScheduleLock::Storage)) {
        return;
    }

    for (const StagingSpec &vn : orig.stagings) {
        if (vn.kind != StagingKind::WrapEdge || vn.stage_loads_in_registers ||
            vn.consumer_funcs.size() != 1 ||
            (vn.memory_type != MemoryType::GPUShared &&
             vn.memory_type != MemoryType::GPUSharedAsync)) {
            continue;
        }
        const FuncNode *cnode = ctx.dag.find_node(vn.consumer_funcs[0]);
        const FuncScheduleSpec *cspec = cnode ? cursor.base.find_func(cnode->name) : nullptr;
        if (!cnode || !cspec || cspec->stages.empty()) {
            continue;
        }
        std::vector<int64_t> c_outer_box;
        if (!cspec->bound_extents.empty()) {
            for (const BoundExtentSpec &be : cspec->bound_extents) {
                c_outer_box.push_back(be.extent);
            }
        } else {
            for (const DimBound &db : cnode->root_bounds) {
                c_outer_box.push_back(db.extent_est);
            }
        }
        GPUCandidateConfig gcfg;
        gcfg.bx = vn.bx > 0 ? vn.bx : ctx.tuning.tactics.clone_block_x;
        gcfg.by = vn.by > 0 ? vn.by : ctx.tuning.tactics.clone_block_y;
        const auto [eff_bx, eff_by] = extract_effective_gpu_threads(*cspec, gcfg);
        gcfg.bx = eff_bx;
        gcfg.by = eff_by;
        gcfg.stage_rvar_in_shared = true;

        StagingSpec upgraded = vn;
        try_attach_register_load_stage_in(
            ctx.dag, node, *cnode, *cspec, c_outer_box, gcfg, ctx.tuning.grammar, upgraded);
        if (!upgraded.stage_loads_in_registers) {
            continue;
        }
        const std::string reg_var = upgraded.reg_compute_at_var;
        cursor.emit(
            "StageOperand:DoubleStageRegister", node, cnode->subgraph_id,
            -0.08 * stage_est_ns(ctx, *cnode),
            "added register double-staging (.in().in()) at " + cnode->name + "." + reg_var +
                " to keep shared-memory panel operands in registers",
            {AddStagingOp{node.topo_index, std::move(upgraded), /*replace_matching=*/true}},
            /*clear_compute_with=*/false, ScheduleLock::Storage, {node.name, cnode->name});
    }

    if (orig.placement != PlacementKind::ComputeAt || orig.memory_type != MemoryType::GPUShared ||
        !orig.stagings.empty() || orig.compute_at_func.empty() || orig.compute_at_var.empty()) {
        return;
    }
    const FuncNode *hnode = ctx.dag.find_node(orig.compute_at_func);
    const FuncScheduleSpec *hspec = hnode ? cursor.base.find_func(hnode->name) : nullptr;
    if (!hnode || !hspec || hspec->stages.empty() || hspec->unroll_factor < 4) {
        return;
    }
    const auto hfp = compute_loop_footprint(*hnode, ctx.trace, hspec->stages[0], orig.compute_at_var);
    if (!hfp.has_value()) {
        return;
    }
    GPUCandidateConfig gcfg;
    gcfg.bx = ctx.tuning.tactics.shared_merge_block_x;
    gcfg.by = ctx.tuning.tactics.shared_merge_block_y;
    const auto [eff_bx, eff_by] = extract_effective_gpu_threads(*hspec, gcfg);
    gcfg.bx = eff_bx;
    gcfg.by = eff_by;
    gcfg.stage_rvar_in_shared = true;

    StagingSpec reg_in;
    reg_in.kind = StagingKind::WrapEdge;
    reg_in.anchor_func = hnode->name;
    reg_in.compute_at_var = orig.compute_at_var;
    reg_in.memory_type = MemoryType::Register;
    reg_in.bx = eff_bx;
    reg_in.by = eff_by;
    try_attach_register_load_stage_in(
        ctx.dag, node, *hnode, *hspec, hfp->pure_box, gcfg, ctx.tuning.grammar, reg_in);
    if (!reg_in.stage_loads_in_registers) {
        return;
    }
    const std::string reg_at_var = reg_in.compute_at_var;
    cursor.emit(
        "StageOperand:DoubleStageRegister", node, hnode->subgraph_id,
        -0.08 * stage_est_ns(ctx, *hnode),
        "added per-thread register load staging (.in()) on GPUShared tile at " + hnode->name +
            "." + reg_at_var,
        {AddStagingOp{node.topo_index, std::move(reg_in)}},
        /*clear_compute_with=*/false, ScheduleLock::Storage, {node.name, hnode->name});
}

void emit_async_shared_copy_groups(const DecisionCursor &cursor, const ResidencyWalkState &st) {
    const TacticContext &ctx = cursor.ctx;
    if (st.async_by_anchor.empty()) {
        return;
    }
    GPUCandidateConfig async_gcfg;
    async_gcfg.use_async_shared_copy = true;
    for (const auto &[key, items] : st.async_by_anchor) {
        const FuncNode *anchor = ctx.dag.find_node(key.first);
        if (!anchor || items.empty()) {
            continue;
        }
        std::vector<EditOp> edits;
        std::set<std::string> mutated;
        uint64_t async_bytes = 0;
        for (const auto &[idx, si] : items) {
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(idx)];
            const FuncScheduleSpec &fs = cursor.base.funcs[static_cast<size_t>(idx)];
            if (si >= fs.stagings.size()) {
                continue;
            }
            std::vector<int64_t> box_est;
            for (const DimBound &db : node.root_bounds) {
                box_est.push_back(db.extent_est);
            }
            StagingSpec upgraded = fs.stagings[si];
            try_upgrade_to_gpu_shared_async(
                node, *anchor, fs.placement, box_est, ctx.target, async_gcfg,
                ctx.tuning.grammar, upgraded);
            if (upgraded.memory_type == MemoryType::GPUSharedAsync) {
                async_bytes += upgraded.est_bytes;
                edits.push_back(AddStagingOp{idx, std::move(upgraded), /*replace_matching=*/true});
                mutated.insert(node.name);
            }
        }
        if (!edits.empty()) {
            const double overlap_frac =
                1.0 - std::clamp(ctx.tuning.pruner.async_staging_overlap_discount, 0.5, 0.99);
            const double delta =
                -overlap_frac * static_cast<double>((std::max)(uint64_t{256}, async_bytes)) /
                (std::max)(1e-3, ctx.hw_model.costs.dram_bw_bytes_per_ns);
            cursor.emit("StageOperand:AsyncSharedCopy", *anchor, anchor->subgraph_id, delta,
                        "upgraded GPUShared .in() panel(s) at " + key.first + "." + key.second +
                            " to GPUSharedAsync (cp.async)",
                        std::move(edits), /*clear_compute_with=*/false, ScheduleLock::Storage,
                        std::move(mutated));
        }
    }
}

struct StencilChainEdge {
    int prod_idx = -1;
    int cons_idx = -1;
    int64_t halo_x = 0;
    int64_t halo_y = 0;
};

std::vector<StencilChainEdge> collect_gpu_stencil_chain_edges(const TacticContext &ctx,
                                                              const ScheduleTree &base_tree,
                                                              const Subgraph &sg,
                                                              int64_t min_stencil_area) {
    std::vector<StencilChainEdge> edges;
    const std::vector<int64_t> unit_box(2, 1);
    for (int ci : sg.func_indices) {
        if (ci < 0 || static_cast<size_t>(ci) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &cnode = ctx.dag.nodes[static_cast<size_t>(ci)];
        if (is_extern_func(cnode) || cnode.stages.size() != 1 || !cnode.stages[0].is_pure ||
            cnode.root_bounds.size() != 2) {
            continue;
        }
        const FuncScheduleSpec *cspec = base_tree.find_func(cnode.name);
        if (!cspec || cspec->placement != PlacementKind::ComputeRoot ||
            cspec->has_lock(ScheduleLock::Stages)) {
            continue;
        }
        for (const EdgeFootprint &ef : cnode.incoming_edges) {
            const FuncNode *cand_p = ctx.dag.find_node(ef.producer_name);
            if (!cand_p) {
                continue;
            }
            const FuncScheduleSpec *ps = base_tree.find_func(cand_p->name);
            if (ps && ps->placement == PlacementKind::ComputeInline && cand_p->producers.size() == 1) {
                cand_p = ctx.dag.find_node(cand_p->producers[0]);
                ps = cand_p ? base_tree.find_func(cand_p->name) : nullptr;
            }
            if (!cand_p || !ps || ps->placement != PlacementKind::ComputeRoot ||
                ps->has_lock(ScheduleLock::Storage) ||
                cand_p->root_bounds.size() != 2 || cand_p->consumers.size() != 1) {
                continue;
            }
            const std::vector<int64_t> ebox =
                compute_exact_producer_box_extents(ctx.dag, *cand_p, cnode, unit_box);
            const int64_t sx = ebox.size() >= 1 ? (std::max<int64_t>)(1, ebox[0]) : 1;
            const int64_t sy = ebox.size() >= 2 ? (std::max<int64_t>)(1, ebox[1]) : 1;
            if (sx * sy >= min_stencil_area) {
                edges.push_back(StencilChainEdge{cand_p->topo_index, cnode.topo_index, sx - 1, sy - 1});
                break;
            }
        }
    }
    return edges;
}

void emit_gpu_chain_staging_for_shape(const DecisionCursor &cursor,
                                      const Subgraph &sg,
                                      const std::vector<StencilChainEdge> &chain_edges,
                                      int load_bx,
                                      int load_by,
                                      int coarsen,
                                      uint64_t cap,
                                      size_t min_edges,
                                      bool shrink_halo_x) {
    const TacticContext &ctx = cursor.ctx;
    int64_t max_hx = 0;
    int64_t max_hy = 0;
    for (const StencilChainEdge &e : chain_edges) {
        max_hx = (std::max)(max_hx, e.halo_x);
        max_hy = (std::max)(max_hy, e.halo_y);
    }
    int eff_bx = load_bx;
    int eff_by = load_by;
    if (shrink_halo_x && max_hx > 0 && (max_hx % coarsen) == 0 && (load_bx * coarsen - max_hx) >= coarsen * 2) {
        eff_bx = static_cast<int>((load_bx * coarsen - max_hx) / coarsen);
    }
    if (max_hy > 0 && (max_hy % coarsen) == 0 && (load_by * coarsen - max_hy) >= coarsen * 2) {
        eff_by = static_cast<int>((load_by * coarsen - max_hy) / coarsen);
    }

    GPUCandidateConfig gcfg;
    gcfg.bx = eff_bx;
    gcfg.by = eff_by;
    gcfg.coarsen_x = coarsen;
    gcfg.coarsen_y = coarsen;
    gcfg.stage_rvar_in_shared = true;
    gcfg.allow_round_up_outer = (ctx.dag.subgraphs.size() == 1);
    gcfg.lattice_level = FusionDepth::AllRoot;

    std::vector<EditOp> sh_edits;
    std::vector<EditOp> reg_edits;
    std::set<std::string> mutated;
    size_t sh_count = 0;
    size_t reg_count = 0;
    uint64_t total_staged_bytes = 0;

    if (!chain_edges.empty()) {
        const int entry_idx = chain_edges.front().prod_idx;
        const FuncNode &entry_node = ctx.dag.nodes[static_cast<size_t>(entry_idx)];
        const FuncScheduleSpec *es_orig = cursor.base.find_func(entry_node.name);
        if (es_orig && !es_orig->has_lock(ScheduleLock::Stages)) {
            FuncScheduleSpec scratch = *es_orig;
            apply_stage_schedules(scratch, entry_node, ctx.trace, ctx.target,
                                  ctx.hw_model.raw_profile, CPUCandidateConfig{}, gcfg,
                                  ctx.tuning.grammar);
            append_stage_plan_ops(entry_idx, scratch, sh_edits);
            sh_edits.push_back(SetNeverPartitionOp{entry_idx, true});
            reg_edits = sh_edits;
        }
    }

    for (const StencilChainEdge &edge : chain_edges) {
        const FuncNode &pnode = ctx.dag.nodes[static_cast<size_t>(edge.prod_idx)];
        const FuncNode &cnode = ctx.dag.nodes[static_cast<size_t>(edge.cons_idx)];
        const FuncScheduleSpec *cs_orig = cursor.base.find_func(cnode.name);
        if (!cs_orig) {
            continue;
        }
        FuncScheduleSpec cs_scratch = *cs_orig;
        apply_stage_schedules(cs_scratch, cnode, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                              CPUCandidateConfig{}, gcfg, ctx.tuning.grammar);
        if (cs_scratch.stages.empty()) {
            continue;
        }
        const SimulatedStage sim = simulate_stage_loops(cnode, ctx.trace, cs_scratch.stages[0]);
        const std::string outer_var = find_simulated_loop(sim, LoopAnnotation::GPUBlock, false);
        if (outer_var.empty()) {
            continue;
        }
        const auto loop_fp = compute_loop_footprint(cnode, ctx.trace, cs_scratch.stages[0], outer_var);
        if (!loop_fp.has_value()) {
            continue;
        }
        const std::vector<int64_t> pbox =
            compute_exact_producer_box_extents(ctx.dag, pnode, cnode, loop_fp->pure_box);
        const uint64_t box_bytes = compute_box_bytes(pnode, pbox);
        if (box_bytes == 0 || box_bytes > cap) {
            continue;
        }

        append_stage_plan_ops(edge.cons_idx, cs_scratch, sh_edits);
        sh_edits.push_back(SetNeverPartitionOp{edge.cons_idx, true});
        append_stage_plan_ops(edge.cons_idx, cs_scratch, reg_edits);
        reg_edits.push_back(SetNeverPartitionOp{edge.cons_idx, true});

        StagingSpec wrap = build_edge_staging_spec(
            ctx, pnode, PlacementKind::ComputeRoot, cnode, cs_scratch, {cnode.name}, outer_var,
            pbox, box_bytes, MemoryType::GPUShared, /*adapt_gpu_threads=*/true,
            /*override_gpu_bx=*/load_bx, /*override_gpu_by=*/load_by);
        const int row_quantum = (std::max)(1, load_bx * (std::max)(1, wrap.vec_lanes));
        if (!pbox.empty() && pbox[0] > 0 && (pbox[0] % row_quantum) == 0) {
            wrap.align_modulus = 0;
        }
        if (pbox.size() >= 2 && wrap.by >= 2 && pbox[1] > wrap.by &&
            (pbox[1] % wrap.by) == 0 &&
            (pbox[1] / wrap.by) <= ctx.tuning.grammar.max_register_tile_dim) {
            wrap.unroll_outer = static_cast<int>(pbox[1] / wrap.by);
        }
        StagingSpec wrap_reg = wrap;
        try_attach_register_load_stage_in(
            ctx.dag, pnode, cnode, cs_scratch, loop_fp->pure_box, gcfg, ctx.tuning.grammar, wrap_reg);

        sh_edits.push_back(AddStagingOp{edge.prod_idx, std::move(wrap), /*replace_matching=*/true});
        mutated.insert(pnode.name);
        mutated.insert(cnode.name);
        total_staged_bytes += box_bytes;
        ++sh_count;

        if (wrap_reg.stage_loads_in_registers) {
            reg_edits.push_back(AddStagingOp{edge.prod_idx, std::move(wrap_reg), /*replace_matching=*/true});
            ++reg_count;
        }
    }

    const FuncNode &sink_node = ctx.dag.nodes[static_cast<size_t>(chain_edges.back().cons_idx)];
    const double delta = tier_staging_delta_ns(ctx, total_staged_bytes, 4.0);
    if (sh_count >= min_edges) {
        cursor.emit(
            "StageOperand:ChainSharedStaging", sink_node, sg.id, delta,
            "staged " + std::to_string(sh_count) + " stencil chain edges in GPUShared with " +
                std::to_string(eff_bx) + "x" + std::to_string(eff_by) + " blocks (" +
                std::to_string(coarsen) + "x" + std::to_string(coarsen) + " coarsened, " +
                std::to_string(load_bx) + "x" + std::to_string(load_by) + " load threads)",
            std::move(sh_edits), /*clear_compute_with=*/false,
            ScheduleLock::Storage | ScheduleLock::Stages, mutated);
    }
    if (reg_count >= min_edges) {
        cursor.emit(
            "StageOperand:ChainDoubleStageRegister", sink_node, sg.id, delta * 1.15,
            "double-staged " + std::to_string(reg_count) +
                " stencil chain edges via GPUShared->Register (.in().in()) with " +
                std::to_string(eff_bx) + "x" + std::to_string(eff_by) + " blocks (" +
                std::to_string(coarsen) + "x" + std::to_string(coarsen) + " coarsened)",
            std::move(reg_edits), /*clear_compute_with=*/false,
            ScheduleLock::Storage | ScheduleLock::Stages, std::move(mutated));
    }
}

void decide_gpu_stencil_chain_staging(const DecisionCursor &cursor, const ResidencyWalkState &st) {
    const TacticContext &ctx = cursor.ctx;
    if (!st.is_gpu) {
        return;
    }
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const uint64_t cap = (std::min)(st.edge_cap, st.shared_budget);
    const int max_wg = (std::max)(ttune.min_gpu_threads_per_block, ctx.hw_model.caps.max_gpu_workgroup_threads);
    const size_t min_edges = static_cast<size_t>((std::max)(2, ttune.chain_staging_min_edges));
    const int64_t min_stencil_area = static_cast<int64_t>((std::max)(2, ttune.chain_staging_min_stencil_area));
    const int coarsen = (std::max)(1, ttune.chain_staging_coarsen_factor);
    const int warp = (std::max)(1, ctx.hw_model.caps.warp_width);
    const int half_warp = (std::max)(4, warp / 2);

    std::vector<std::pair<int, int>> block_shapes;
    if (warp * ttune.shared_merge_block_y <= max_wg) {
        block_shapes.emplace_back(warp, ttune.shared_merge_block_y);
    } else {
        block_shapes.emplace_back(half_warp, half_warp);
    }
    for (const Subgraph &sg : ctx.dag.subgraphs) {
        if ((ctx.target_subgraph_id >= 0 && sg.id != ctx.target_subgraph_id) ||
            sg.func_indices.size() <= min_edges) {
            continue;
        }
        const bool has_partial_shared = std::any_of(
            sg.func_indices.begin(), sg.func_indices.end(), [&](int fi) {
                return fi >= 0 && static_cast<size_t>(fi) < cursor.base.funcs.size() &&
                       cursor.base.funcs[static_cast<size_t>(fi)].memory_type == MemoryType::GPUShared;
            });
        if (has_partial_shared) {
            continue;
        }
        const std::vector<StencilChainEdge> chain_edges =
            collect_gpu_stencil_chain_edges(ctx, cursor.base, sg, min_stencil_area);
        if (chain_edges.size() < min_edges) {
            continue;
        }
        for (const auto &[load_bx, load_by] : block_shapes) {
            if (load_bx <= 0 || load_by <= 0 || load_bx * load_by > max_wg) {
                continue;
            }
            emit_gpu_chain_staging_for_shape(
                cursor, sg, chain_edges, load_bx, load_by, coarsen, cap, min_edges,
                /*shrink_halo_x=*/true);
            int64_t max_hx = 0;
            int64_t max_hy = 0;
            for (const StencilChainEdge &e : chain_edges) {
                max_hx = (std::max)(max_hx, e.halo_x);
                max_hy = (std::max)(max_hy, e.halo_y);
            }
            const int shrunk_bx =
                (max_hx > 0 && (max_hx % coarsen) == 0 && (load_bx * coarsen - max_hx) >= coarsen * 2) ?
                    static_cast<int>((load_bx * coarsen - max_hx) / coarsen) :
                    load_bx;
            const int shrunk_by =
                (max_hy > 0 && (max_hy % coarsen) == 0 && (load_by * coarsen - max_hy) >= coarsen * 2) ?
                    static_cast<int>((load_by * coarsen - max_hy) / coarsen) :
                    load_by;
            if (shrunk_bx != load_bx && ((shrunk_bx * shrunk_by) % warp) != 0) {
                emit_gpu_chain_staging_for_shape(
                    cursor, sg, chain_edges, load_bx, load_by, coarsen, cap, min_edges,
                    /*shrink_halo_x=*/false);
            }
        }
    }
}

void decide_cegar_reorder_storage(const DecisionCursor &cursor, const FuncNode &node) {
    const TacticContext &ctx = cursor.ctx;
    const FuncProfileMetrics metrics = lookup_func_metrics(ctx, node.name);
    const FuncScheduleSpec *orig = cursor.base.find_func(node.name);
    if (orig == nullptr) {
        return;
    }
    const double strided_gain =
        -(1.0 - 1.0 / (std::max)(1.05, ctx.hw_model.costs.strided_simd_penalty)) *
        stage_est_ns(ctx, node);

    if (metrics.gathers + metrics.scatters > 0 &&
        orig->placement != PlacementKind::ComputeInline && !orig->stages.empty() &&
        !node.stages.empty() && node.stages[0].pure_dims.size() >= 2) {
        if (!node.is_output && !node.is_extern && !node.is_structural_cut &&
            node.root_bounds.size() >= 2 && !orig->has_lock(ScheduleLock::Storage)) {
            const std::string &d0 = node.root_bounds[0].var;
            const bool currently_planar = orig->storage_order.empty() || orig->storage_order[0] == d0;
            if (!currently_planar) {
                propose_storage_layout_func(
                    cursor.out, "ReorderStorage:GatherScatterLayout", node, {}, "", 0,
                    /*reset_storage_order=*/true, /*clear_alignment=*/true, strided_gain,
                    "restored planar storage order to improve contiguous gather/scatter access");
            } else {
                std::vector<std::string> order;
                if (node.root_bounds.size() >= 3) {
                    order = {node.root_bounds[2].var, node.root_bounds[0].var, node.root_bounds[1].var};
                    for (size_t d = 3; d < node.root_bounds.size(); ++d) {
                        order.push_back(node.root_bounds[d].var);
                    }
                } else {
                    order = {node.root_bounds[1].var, node.root_bounds[0].var};
                }
                const std::string align_dim = order[0];
                propose_storage_layout_func(
                    cursor.out, "ReorderStorage:GatherScatterLayout", node, std::move(order),
                    align_dim, 0, /*reset_storage_order=*/false, /*clear_alignment=*/false,
                    strided_gain,
                    "transposed storage order to put " + align_dim +
                        " innermost to reduce gather/scatter strides");
            }
        }

        const StageScheduleSpec &st0 = orig->stages[0];
        if (!orig->has_lock(ScheduleLock::Stages) && st0.stage_index == 0 &&
            st0.reorder_vars.size() >= 2) {
            const std::string &v0 = st0.reorder_vars[0];
            const std::string &v1 = st0.reorder_vars[1];
            const LoopAnnotation a0 = get_loop_annotation(st0, v0);
            const LoopAnnotation a1 = get_loop_annotation(st0, v1);
            const bool can_swap =
                a0 != LoopAnnotation::Parallel && a1 != LoopAnnotation::Parallel &&
                a0 != LoopAnnotation::GPUBlock && a1 != LoopAnnotation::GPUBlock &&
                !is_var_referenced_externally(cursor.base, node.name, v0) &&
                !is_var_referenced_externally(cursor.base, node.name, v1);
            if (can_swap) {
                StageScheduleSpec new_st = st0;
                std::swap(new_st.reorder_vars[0], new_st.reorder_vars[1]);
                if (a0 != LoopAnnotation::Vectorize) {
                    propose_stage_loops_func(
                        cursor.out, "ReorderStorage:GatherScatterLayout", node, std::move(new_st),
                        strided_gain,
                        "swapped inner loops (" + v0 + ", " + v1 + ") to improve gather/scatter locality",
                        ScheduleLock::Stages, /*clear_compute_with=*/true);
                    cursor.out.back().stage = DecisionStage::Residency;
                } else if (a1 == LoopAnnotation::Serial && !orig->has_lock(ScheduleLock::SplitFactors)) {
                    for (SplitDirective &sp : new_st.splits) {
                        if (sp.inner_var == v1 && !sp.is_rvar) {
                            sp.factor = (std::max)(sp.factor, natural_output_lanes(node, ctx.hw_model));
                            set_loop_annotation(new_st, v0, LoopAnnotation::Serial);
                            set_loop_annotation(new_st, v1, LoopAnnotation::Vectorize);
                            propose_stage_loops_func(
                                cursor.out, "ReorderStorage:GatherScatterLayout", node,
                                std::move(new_st), strided_gain,
                                "swapped inner loops (" + v0 + ", " + v1 + ") and re-vectorized " +
                                    v1 + " to avoid gather/scatter SIMD penalty",
                                ScheduleLock::Stages, /*clear_compute_with=*/true);
                            cursor.out.back().stage = DecisionStage::Residency;
                            break;
                        }
                    }
                }
            }
        }
    }

    if (node.is_output || node.is_extern || node.root_bounds.size() < 2 || node.consumers.empty() ||
        orig->placement != PlacementKind::ComputeRoot || orig->has_lock(ScheduleLock::Storage)) {
        return;
    }
    const std::vector<std::string> p_args = get_pure_storage_args(node);
    if (p_args.size() < 2) {
        return;
    }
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
            cursor.out, "ReorderStorage:AlignStorage", node, std::move(new_order), inner_dim, 0,
            /*reset_storage_order=*/false, /*clear_alignment=*/false, strided_gain,
            "reordered storage so consumer reuse dimension " + inner_dim + " is unit-stride");
        break;
    }
}

}  // namespace

void make_residency_proposals(const TacticContext &ctx,
                              const ScheduleTree &base_tree,
                              std::vector<Proposal> &out) {
    const DecisionCursor cursor{ctx, base_tree, out, ctx.missed_log, DecisionStage::Residency};

    if (ctx.matches_triggers(kStageOperandTriggers)) {
        ResidencyWalkState st(ctx);
        const bool check_async =
            st.is_gpu && ctx.tuning.grammar.enable_gpu_shared_async &&
            !ctx.hw_model.caps.async_copy_units.empty();

        // Single pass over `ctx.dag.nodes` dispatching tier promotion, edge/RVar/gather staging,
        // cp.async collection, and shared->register double-staging.
        for (const FuncNode &node : ctx.dag.nodes) {
            if (is_extern_func(node)) {
                continue;
            }
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig) {
                continue;
            }
            decide_memory_tier_promotion(cursor, st, node, *orig);
            decide_edge_operand_staging(cursor, st, node, *orig);
            decide_transpose_tile_staging(cursor, st, node, *orig);
            decide_rvar_slice_staging(cursor, st, node, *orig);
            decide_external_gather_staging(cursor, st, node, *orig);
            if (check_async && !orig->stagings.empty() && !orig->has_lock(ScheduleLock::Storage)) {
                for (size_t si = 0; si < orig->stagings.size(); ++si) {
                    const StagingSpec &vn = orig->stagings[si];
                    const FuncNode *anchor = ctx.dag.find_node(vn.effective_anchor_func());
                    if (anchor && wrap_edge_supports_async_copy(node, anchor, vn, ctx.hw_model.caps)) {
                        st.async_by_anchor[{anchor->name, vn.compute_at_var}].emplace_back(
                            node.topo_index, si);
                    }
                }
            }
            decide_double_stage_register(cursor, node, *orig);
        }
        decide_gpu_stencil_chain_staging(cursor, st);
        emit_async_shared_copy_groups(cursor, st);
    }

    if (ctx.matches_triggers(kReorderStorageTriggers) && ctx.wants_cegar()) {
        for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
            if (b_idx >= 0 && b_idx < static_cast<int>(ctx.dag.nodes.size())) {
                decide_cegar_reorder_storage(cursor, ctx.dag.nodes[static_cast<size_t>(b_idx)]);
            }
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
