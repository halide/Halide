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

namespace {

const TransferEngineSpec *find_async_shared_copy_engine(const HardwareCapabilities &caps) {
    if (const TransferEngineSpec *eng = caps.find_transfer_engine(
            MemoryTierId::DRAM, MemoryTierId::GPUSharedAsync,
            TransferKind::AsyncGlobalToShared)) {
        return eng;
    }
    return caps.find_transfer_engine(MemoryTierId::DRAM, MemoryTierId::GPUShared,
                                     TransferKind::AsyncGlobalToShared);
}

}  // namespace

bool wrap_edge_supports_async_copy(const FuncNode &node, const FuncNode *anchor,
                                   const StagingSpec &vn, const HardwareCapabilities &caps) {
    const TransferEngineSpec *async_eng = find_async_shared_copy_engine(caps);
    if (vn.kind != StagingKind::WrapEdge || vn.memory_type != MemoryType::GPUShared ||
        (async_eng == nullptr && caps.async_copy_units.empty()) || node.num_tuple_elements != 1 ||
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
    if (async_eng != nullptr &&
        (async_eng->can_transfer_vector(elem_bytes, (std::max)(1, vn.vec_lanes), ext0, vn.bx,
                                        anchor_const) ||
         async_eng->can_transfer_scalar(elem_bytes))) {
        return true;
    }
    for (const AsyncCopySpec &spec : caps.async_copy_units) {
        if (spec.can_transfer_vector(elem_bytes, (std::max)(1, vn.vec_lanes), ext0, vn.bx,
                                     anchor_const) ||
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
    const ExecutionHierarchy &hierarchy;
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
    std::map<std::pair<std::string, std::string>, std::vector<std::pair<int, size_t>>>
        async_by_anchor;

    explicit ResidencyWalkState(const TacticContext &ctx)
        : hierarchy(ctx.hw_model.hierarchy),
          stack_budget(tier_budget_bytes(ctx, MemoryTierId::CPUStack)),
          l1_budget(tier_budget_bytes(ctx, MemoryTierId::L1D)),
          l2_budget(tier_budget_bytes(ctx, MemoryTierId::L2)),
          shared_budget(tier_budget_bytes(ctx, MemoryTierId::GPUShared)),
          min_stencil_span(
              (std::max<int64_t>)(2, ctx.tuning.tactics.multi_consumer_stencil_min_area)) {
        const uint64_t hw_sh = ctx.hw_model.raw_profile.gpu.threadgroup_memory_bytes > 0 ?
                                   ctx.hw_model.raw_profile.gpu.threadgroup_memory_bytes :
                                   shared_budget;
        edge_cap = hierarchy.has_shared_scratchpad() ? hw_sh : stack_budget;
        rvar_tier_budget = hierarchy.has_shared_scratchpad() ? shared_budget : l2_budget;
        ext_gather_cap = hierarchy.has_shared_scratchpad() ? (shared_budget / 2) :
                                                             (std::min)(stack_budget, l1_budget);
    }
};

void decide_memory_tier_promotion(const DecisionCursor &cursor, const ResidencyWalkState &st,
                                  const FuncNode &node, const FuncScheduleSpec &orig) {
    if ((cursor.ctx.target_subgraph_id >= 0 && node.subgraph_id != cursor.ctx.target_subgraph_id) ||
        node.is_output || orig.placement != PlacementKind::ComputeAt ||
        orig.memory_type != MemoryType::Auto || orig.has_lock(ScheduleLock::Storage) ||
        orig.est_l1_bytes == 0) {
        return;
    }
    const uint64_t bytes = orig.est_l1_bytes;
    if (!st.hierarchy.has_shared_scratchpad() && bytes <= st.stack_budget && !orig.hoist_storage) {
        cursor.emit("StageOperand:MemoryTierPromotion", node, node.subgraph_id,
                    tier_staging_delta_ns(cursor.ctx, bytes, 2.0),
                    "promoted nested tile buffer (" + format_bytes(static_cast<double>(bytes)) +
                        " <= " + format_bytes(static_cast<double>(st.stack_budget)) +
                        " stack budget) to MemoryType::Stack",
                    {make_mem_type_op(node.topo_index, MemoryType::Stack)},
                    /*clear_compute_with=*/false, ScheduleLock::Storage, {node.name});
    } else if (st.hierarchy.has_shared_scratchpad() && bytes <= st.shared_budget / 2) {
        cursor.emit("StageOperand:MemoryTierPromotion", node, node.subgraph_id,
                    tier_staging_delta_ns(cursor.ctx, bytes, 3.0),
                    "promoted nested GPU tile (" + format_bytes(static_cast<double>(bytes)) +
                        ") to GPUShared memory for cross-thread reuse",
                    {make_mem_type_op(node.topo_index, MemoryType::GPUShared)},
                    /*clear_compute_with=*/false, ScheduleLock::Storage, {node.name});
    }
}

int find_single_reused_read_stage(const FuncNode &pnode, const FuncNode &cnode,
                                  int64_t min_stencil_span, const ExecutionHierarchy &hierarchy) {
    const bool shared_scratch = hierarchy.has_shared_scratchpad();
    bool has_reuse = false;
    std::set<int> reading_stages;
    for (const EdgeFootprint &ef : cnode.incoming_edges) {
        if (ef.producer_name != pnode.name) {
            continue;
        }
        reading_stages.insert(ef.consumer_stage);
        const int64_t sx = !ef.stencil_span_per_dim.empty() ? ef.stencil_span_per_dim[0] : 1;
        const int64_t sy = ef.stencil_span_per_dim.size() >= 2 ? ef.stencil_span_per_dim[1] : 1;
        if (ef.binds_rvar_to_pure_dim || sx >= min_stencil_span || sy >= min_stencil_span ||
            (ef.call_site_count >= 2 &&
             (!shared_scratch || sx >= 2 || sy >= 2 || ef.is_upsample || ef.is_downsample)) ||
            (!shared_scratch &&
             std::any_of(ef.stencil_span_per_dim.begin(), ef.stencil_span_per_dim.end(),
                         [&](int64_t sp) { return sp >= min_stencil_span; }))) {
            has_reuse = true;
        }
    }
    return (has_reuse && reading_stages.size() == 1) ? *reading_stages.begin() : -1;
}

std::string find_stage_staging_anchor_var(const FuncNode &anchor_node, const TraceReport *trace,
                                          const StageScheduleSpec &read_st,
                                          const ExecutionHierarchy &hierarchy,
                                          bool descend_to_inner_serial) {
    const SimulatedStage sim = simulate_stage_loops(anchor_node, trace, read_st);
    if (!sim.valid || sim.inner_to_outer.empty()) {
        return {};
    }
    if (hierarchy.has_simt_workgroups()) {
        return find_simulated_loop(sim, hierarchy.grid_annotation, /*from_outer=*/false);
    }
    int par_pos = -1;
    for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
        if (sim.inner_to_outer[k].annotation == LoopAnnotation::Parallel) {
            par_pos = k;
            break;
        }
    }
    const int outer_pos = par_pos >= 0 ? par_pos : static_cast<int>(sim.inner_to_outer.size()) - 1;
    if (descend_to_inner_serial) {
        for (int k = outer_pos - 1; k >= 0; --k) {
            if (!sim.inner_to_outer[k].is_rvar &&
                sim.inner_to_outer[k].annotation == LoopAnnotation::Serial) {
                return sim.inner_to_outer[k].var;
            }
        }
    }
    return sim.inner_to_outer[outer_pos].var;
}

bool edge_is_subspace_invariant(const FuncNode &pnode, const FuncNode &cnode,
                                const EdgeFootprint &ef) {
    if (ef.has_data_dependent_gather) {
        return false;
    }
    if (pnode.root_bounds.size() != cnode.root_bounds.size()) {
        return pnode.root_bounds.size() < cnode.root_bounds.size();
    }
    if (std::any_of(ef.relation.dims.begin(), ef.relation.dims.end(),
                    [](const DimRelation &dr) { return dr.is_data_dependent(); })) {
        return false;
    }
    const int n_cpure = static_cast<int>((std::min<size_t>)(30, cnode.root_bounds.size()));
    for (int cd = 0; cd < n_cpure; ++cd) {
        if (cnode.root_bounds[cd].extent_est < 2) {
            continue;
        }
        const uint32_t bit = uint32_t{1} << cd;
        if (std::none_of(ef.relation.dims.begin(), ef.relation.dims.end(),
                         [&](const DimRelation &dr) { return (dr.var_dep_mask & bit) != 0; })) {
            return true;
        }
    }
    return false;
}

int find_subspace_invariant_read_stage(const FuncNode &pnode, const FuncNode &cnode,
                                       std::vector<const EdgeFootprint *> &edges_out) {
    edges_out.clear();
    std::set<int> reading_stages;
    for (const EdgeFootprint &ef : cnode.incoming_edges) {
        if (ef.producer_name != pnode.name) {
            continue;
        }
        reading_stages.insert(ef.consumer_stage);
        if (!edge_is_subspace_invariant(pnode, cnode, ef)) {
            return -1;
        }
        edges_out.push_back(&ef);
    }
    return (!edges_out.empty() && reading_stages.size() == 1) ? *reading_stages.begin() : -1;
}

std::vector<int64_t> root_extents_box(const FuncNode &node, int64_t min_val = 0) {
    std::vector<int64_t> box;
    box.reserve(node.root_bounds.size());
    for (const DimBound &db : node.root_bounds) {
        box.push_back(min_val > 0 ? (std::max)(min_val, db.extent_est) : db.extent_est);
    }
    return box;
}

const char *fast_tile_mem_label(const ExecutionHierarchy &hierarchy) {
    return hierarchy.has_shared_scratchpad() ? "GPUShared" : "Stack";
}

const char *staging_mem_label(const StagingSpec &wrap, const ExecutionHierarchy &hierarchy) {
    return wrap.memory_type == MemoryType::GPUSharedAsync ? "GPUSharedAsync" :
                                                            fast_tile_mem_label(hierarchy);
}

void attach_stack_wrapper_bounds(const FuncNode &pnode, const std::vector<int64_t> &pbox,
                                 StagingSpec &wrap) {
    const std::vector<std::string> pargs = get_pure_storage_args(pnode);
    for (size_t d = 0; d < pargs.size() && d < pbox.size() && d < pnode.root_bounds.size(); ++d) {
        if (pbox[d] >= 1) {
            wrap.bound_extents.push_back(
                BoundExtentSpec{pargs[d], static_cast<int>(pbox[d]), /*storage_only=*/true});
        }
    }
}

bool compute_staged_box_at_loop(const TacticContext &ctx, const FuncNode &pnode,
                                const FuncNode &anchor_node, const StageScheduleSpec &read_st,
                                const std::string &at_var, uint64_t max_bytes,
                                std::vector<int64_t> &pbox_out, uint64_t &bytes_out,
                                std::vector<int64_t> *anchor_box_out = nullptr) {
    if (at_var.empty()) {
        return false;
    }
    const auto loop_fp = compute_loop_footprint(anchor_node, ctx.trace, read_st, at_var);
    if (!loop_fp.has_value()) {
        return false;
    }
    pbox_out = compute_exact_producer_box_extents(ctx.dag, pnode, anchor_node, loop_fp->pure_box);
    bytes_out = compute_box_bytes(pnode, pbox_out);
    if (bytes_out == 0 || bytes_out > max_bytes) {
        return false;
    }
    if (anchor_box_out != nullptr) {
        *anchor_box_out = loop_fp->pure_box;
    }
    return true;
}

struct SingleConsumerAnchor {
    const FuncNode *cnode = nullptr;
    const FuncScheduleSpec *cspec = nullptr;
    const FuncNode *anchor_node = nullptr;
    const FuncScheduleSpec *anchor_spec = nullptr;
    bool rejected_nested_consumer = false;
};

SingleConsumerAnchor resolve_single_consumer_anchor(const DecisionCursor &cursor,
                                                    const FuncNode &pnode,
                                                    bool allow_nested_consumer) {
    SingleConsumerAnchor res;
    const TacticContext &ctx = cursor.ctx;
    const FuncNode *cnode = !pnode.consumer_indices.empty() ?
                                ctx.dag.node_at(pnode.consumer_indices[0]) :
                                cursor.node_by_name(pnode.consumers[0]);
    if (!cnode || is_extern_func(*cnode) ||
        (ctx.target_subgraph_id >= 0 && cnode->subgraph_id != ctx.target_subgraph_id &&
         pnode.subgraph_id != ctx.target_subgraph_id)) {
        return res;
    }
    const FuncScheduleSpec *cspec = cursor.spec_for(*cnode);
    if (!cspec || cspec->placement == PlacementKind::ComputeInline || cspec->stages.empty()) {
        return res;
    }
    res.cnode = cnode;
    res.cspec = cspec;
    if (cspec->placement == PlacementKind::ComputeRoot) {
        res.anchor_node = cnode;
        res.anchor_spec = cspec;
        return res;
    }
    if (!allow_nested_consumer || cspec->placement != PlacementKind::ComputeAt ||
        cspec->compute_at_func.empty()) {
        res.rejected_nested_consumer = true;
        return res;
    }
    const FuncNode *anchor = cursor.node_by_name(cspec->compute_at_func);
    const FuncScheduleSpec *aspec = anchor ? cursor.spec_for(*anchor) : nullptr;
    if (anchor && aspec && aspec->placement == PlacementKind::ComputeRoot && !aspec->stages.empty()) {
        res.anchor_node = anchor;
        res.anchor_spec = aspec;
    }
    return res;
}

void decide_subspace_table_hoisting(const DecisionCursor &cursor, ResidencyWalkState &st,
                                    const FuncNode &pnode, const FuncScheduleSpec &pspec) {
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

    if (!st.hierarchy.has_simt_workgroups() && pspec.placement == PlacementKind::ComputeInline &&
        !pnode.is_wrapper && !pnode.root_bounds.empty() && pnode.estimated_root_bytes > 0 &&
        static_cast<uint64_t>(pnode.estimated_root_bytes) <= st.l1_budget) {
        const std::vector<int64_t> root_pbox = root_extents_box(pnode, 1);
        double max_root_reuse = 0.0;
        int best_sg_id = pnode.subgraph_id;
        detail::for_each_direct_consumer_id(ctx.dag, pnode, [&](FuncId cid) {
            const FuncNode *cn = ctx.dag.node_at(cid);
            if (!cn || is_extern_func(*cn)) {
                return;
            }
            const std::vector<int64_t> root_cbox = root_extents_box(*cn, 1);
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if ((ef.producer_idx == pnode.topo_index ||
                     (ef.producer_idx == kInvalidFuncId && ef.producer_name == pnode.name)) &&
                    edge_is_subspace_invariant(pnode, *cn, ef)) {
                    const double r = ef.relation.reuse_ratio(root_cbox, root_pbox);
                    if (r > max_root_reuse) {
                        max_root_reuse = r;
                        best_sg_id = cn->subgraph_id;
                    }
                }
            }
        });
        if (max_root_reuse >= 2.0 &&
            (ctx.target_subgraph_id < 0 || pnode.subgraph_id == ctx.target_subgraph_id ||
             best_sg_id == ctx.target_subgraph_id)) {
            const uint64_t root_bytes =
                static_cast<uint64_t>((std::max<int64_t>)(64, pnode.estimated_root_bytes));
            cursor.emit("StageOperand:EdgeOperand", pnode, best_sg_id,
                        tier_staging_delta_ns(ctx, root_bytes, 2.5),
                        "hoisted inlined subspace/axis table (" +
                            format_bytes(static_cast<double>(root_bytes)) +
                            ", reuse=" + std::to_string(static_cast<int>(max_root_reuse)) +
                            "x) to vectorized ComputeRoot",
                        {PlaceRootOp{pnode.topo_index, /*keep_loops=*/false}},
                        /*clear_compute_with=*/false, ScheduleLock::Placement, {pnode.name});
        }
    }

    if (pnode.consumers.size() != 1 || pspec.has_lock(ScheduleLock::Storage)) {
        return;
    }
    const SingleConsumerAnchor target_anchor =
        resolve_single_consumer_anchor(cursor, pnode, /*allow_nested_consumer=*/true);
    if (!target_anchor.anchor_node || !target_anchor.anchor_spec) {
        return;
    }
    std::vector<const EdgeFootprint *> sub_edges;
    const int read_stage = find_subspace_invariant_read_stage(pnode, *target_anchor.cnode, sub_edges);
    const StageScheduleSpec *read_st =
        read_stage >= 0 ?
            find_stage_spec(*target_anchor.anchor_spec,
                            (target_anchor.anchor_node == target_anchor.cnode) ? read_stage : 0) :
            nullptr;
    if (read_st == nullptr || sub_edges.empty()) {
        return;
    }
    const std::string at_var = find_stage_staging_anchor_var(
        *target_anchor.anchor_node, ctx.trace, *read_st, st.hierarchy,
        /*descend_to_inner_serial=*/false);
    const auto loop_fp =
        at_var.empty() ?
            std::nullopt :
            compute_loop_footprint(*target_anchor.anchor_node, ctx.trace, *read_st, at_var);
    if (!loop_fp.has_value()) {
        return;
    }
    const std::vector<int64_t> cbox =
        (target_anchor.anchor_node == target_anchor.cnode) ?
            loop_fp->pure_box :
            compute_exact_producer_box_extents(ctx.dag, *target_anchor.cnode,
                                               *target_anchor.anchor_node, loop_fp->pure_box);
    const std::vector<int64_t> pbox =
        compute_exact_producer_box_extents(ctx.dag, pnode, *target_anchor.anchor_node,
                                           loop_fp->pure_box);
    double best_tile_reuse = 0.0;
    for (const EdgeFootprint *ef : sub_edges) {
        best_tile_reuse = (std::max)(best_tile_reuse, ef->relation.reuse_ratio(cbox, pbox));
    }
    const uint64_t box_bytes = compute_box_bytes(pnode, pbox);
    const uint64_t cap = st.hierarchy.has_shared_scratchpad() ? st.shared_budget : st.stack_budget;
    if (best_tile_reuse < 2.0 || box_bytes == 0 || box_bytes > cap) {
        return;
    }

    StagingSpec wrap = build_edge_staging_spec(
        ctx, pnode, pspec.placement, *target_anchor.anchor_node, *target_anchor.anchor_spec,
        {target_anchor.cnode->name}, at_var, pbox, box_bytes, st.hierarchy.fast_tile_memory_type());
    if (!st.hierarchy.has_shared_scratchpad()) {
        attach_stack_wrapper_bounds(pnode, pbox, wrap);
    }
    const char *mem_lbl = staging_mem_label(wrap, st.hierarchy);
    cursor.emit("StageOperand:EdgeOperand", pnode, target_anchor.cnode->subgraph_id,
                tier_staging_delta_ns(ctx, box_bytes, 3.0),
                "staged subspace/axis operand (" + format_bytes(static_cast<double>(box_bytes)) +
                    ", reuse=" + std::to_string(static_cast<int>(best_tile_reuse)) + "x) in " +
                    mem_lbl + " via .in(" + target_anchor.cnode->name + ") at " +
                    target_anchor.anchor_node->name + "." + at_var,
                {AddStagingOp{pnode.topo_index, std::move(wrap)}}, /*clear_compute_with=*/false,
                ScheduleLock::Placement | ScheduleLock::Storage,
                {pnode.name, target_anchor.cnode->name});
    ++st.edge_staged_count;
}

void decide_edge_operand_staging(const DecisionCursor &cursor, ResidencyWalkState &st,
                                 const FuncNode &pnode, const FuncScheduleSpec &pspec) {
    const TacticContext &ctx = cursor.ctx;
    if (st.edge_staged_count >= ctx.tuning.tactics.external_gather_max_producers ||
        pnode.is_output) {
        return;
    }
    const bool is_simt_raw_wrap =
        st.hierarchy.has_shared_scratchpad() && pnode.is_wrapper && pnode.producers.empty();
    if (pnode.consumers.size() != 1 ||
        (pspec.placement != PlacementKind::ComputeRoot && !is_simt_raw_wrap) ||
        pspec.has_lock(ScheduleLock::Placement) || has_staging(pspec, StagingKind::WrapEdge)) {
        decide_subspace_table_hoisting(cursor, st, pnode, pspec);
        return;
    }
    const SingleConsumerAnchor target_anchor =
        resolve_single_consumer_anchor(cursor, pnode, /*allow_nested_consumer=*/is_simt_raw_wrap);
    if (target_anchor.rejected_nested_consumer) {
        decide_subspace_table_hoisting(cursor, st, pnode, pspec);
        return;
    }
    if (!target_anchor.anchor_node || !target_anchor.anchor_spec) {
        return;
    }

    const int reuse_stage = find_single_reused_read_stage(pnode, *target_anchor.cnode,
                                                          st.min_stencil_span, st.hierarchy);
    const StageScheduleSpec *read_st =
        reuse_stage >= 0 ?
            find_stage_spec(*target_anchor.anchor_spec,
                            (target_anchor.anchor_node == target_anchor.cnode) ? reuse_stage : 0) :
            nullptr;
    if (read_st == nullptr) {
        decide_subspace_table_hoisting(cursor, st, pnode, pspec);
        return;
    }
    const std::string at_var = find_stage_staging_anchor_var(
        *target_anchor.anchor_node, ctx.trace, *read_st, st.hierarchy,
        /*descend_to_inner_serial=*/true);
    std::vector<int64_t> pbox;
    uint64_t box_bytes = 0;
    if ((!st.hierarchy.has_shared_scratchpad() && pspec.placement == PlacementKind::ComputeAt &&
         pspec.compute_at_func == target_anchor.anchor_node->name &&
         pspec.compute_at_var == at_var) ||
        !compute_staged_box_at_loop(ctx, pnode, *target_anchor.anchor_node, *read_st, at_var,
                                    st.edge_cap, pbox, box_bytes)) {
        return;
    }

    StagingSpec wrap = build_edge_staging_spec(
        ctx, pnode, pspec.placement, *target_anchor.anchor_node, *target_anchor.anchor_spec,
        {target_anchor.cnode->name}, at_var, pbox, box_bytes, st.hierarchy.fast_tile_memory_type());
    const char *mem_lbl = staging_mem_label(wrap, st.hierarchy);
    cursor.emit("StageOperand:EdgeOperand", pnode, target_anchor.cnode->subgraph_id,
                tier_staging_delta_ns(ctx, box_bytes, 3.0),
                "staged reused " + format_bytes(static_cast<double>(box_bytes)) +
                    " operand tile in " + mem_lbl + " via .in(" + target_anchor.cnode->name +
                    ") at " + target_anchor.anchor_node->name + "." + at_var,
                {AddStagingOp{pnode.topo_index, std::move(wrap)}}, /*clear_compute_with=*/false,
                ScheduleLock::Placement | ScheduleLock::Storage,
                {pnode.name, target_anchor.cnode->name});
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

StageScheduleSpec build_transpose_stage_plan(const FuncNode &node, const TacticContext &ctx,
                                             const ExecutionHierarchy &hierarchy, int nat_vec,
                                             int dim_x, int dim_y, bool has_chan_d0, int tx_used,
                                             int ty_used, std::string &tile_anchor_out) {
    StageScheduleSpec tst;
    tst.stage_index = 0;
    const std::string &var_c = node.root_bounds[0].var;
    const std::string &var_x = node.root_bounds[dim_x].var;
    const std::string &var_y = node.root_bounds[dim_y].var;
    const int64_t ext0 = node.root_bounds[0].extent_est;

    if (!hierarchy.has_simt_workgroups()) {
        if (tx_used > nat_vec) {
            tst.splits.push_back(
                {var_x, "pg_tr_xo", "pg_tr_xt", tx_used, TailStrategy::GuardWithIf, false});
            tst.splits.push_back(
                {"pg_tr_xt", "pg_tr_xti", "pg_tr_xi", nat_vec, TailStrategy::GuardWithIf, false});
            tst.reorder_vars = has_chan_d0 ?
                                   std::vector<std::string>{"pg_tr_xi", var_c, "pg_tr_xti"} :
                                   std::vector<std::string>{"pg_tr_xi", "pg_tr_xti"};
        } else {
            tst.splits.push_back(
                {var_x, "pg_tr_xo", "pg_tr_xi", tx_used, TailStrategy::GuardWithIf, false});
            tst.reorder_vars = has_chan_d0 ? std::vector<std::string>{"pg_tr_xi", var_c} :
                                             std::vector<std::string>{"pg_tr_xi"};
        }
        tst.bindings.push_back({"pg_tr_xi", LoopAnnotation::Vectorize, false});
        if (has_chan_d0 && ext0 >= 2) {
            tst.bindings.push_back({var_c, LoopAnnotation::Unroll, false});
        }
        tst.splits.push_back(
            {var_y, "pg_tr_yo", "pg_tr_yi", ty_used, TailStrategy::GuardWithIf, false});
        tst.reorder_vars.push_back("pg_tr_yi");

        std::vector<std::string> non_unit_outer = {"pg_tr_xo", "pg_tr_yo"};
        std::vector<std::string> unit_outer;
        for (size_t d = 1; d < node.root_bounds.size(); ++d) {
            if (static_cast<int>(d) == dim_x || static_cast<int>(d) == dim_y) {
                continue;
            }
            (node.root_bounds[d].extent_est > 1 ? non_unit_outer : unit_outer)
                .push_back(node.root_bounds[d].var);
        }
        tst.reorder_vars.insert(tst.reorder_vars.end(), non_unit_outer.begin(),
                                non_unit_outer.end());
        tst.reorder_vars.insert(tst.reorder_vars.end(), unit_outer.begin(), unit_outer.end());
        std::string cur_par = non_unit_outer[0];
        for (size_t k = 1; k < non_unit_outer.size(); ++k) {
            const std::string fn =
                (k + 1 == non_unit_outer.size()) ? "pg_tr_par" : ("pg_tr_p" + std::to_string(k));
            tst.fuses.push_back({cur_par, non_unit_outer[k], fn});
            cur_par = fn;
        }
        tile_anchor_out = cur_par;
        if (ctx.hw_model.caps.supports_cpu_threads) {
            tst.bindings.push_back({tile_anchor_out, LoopAnnotation::Parallel, false});
        }
        return tst;
    }

    tst.splits.push_back(
        {var_x, "pg_tr_xo", "pg_tr_xi", tx_used, TailStrategy::GuardWithIf, false});
    tst.splits.push_back(
        {var_y, "pg_tr_yo", "pg_tr_yi", ty_used, TailStrategy::GuardWithIf, false});
    if (has_chan_d0) {
        tst.reorder_vars.push_back(var_c);
        if (ext0 >= 2) {
            tst.bindings.push_back({var_c, LoopAnnotation::Unroll, false});
        }
    }
    tst.reorder_vars.insert(tst.reorder_vars.end(),
                            {"pg_tr_xi", "pg_tr_yi", "pg_tr_xo", "pg_tr_yo"});
    tst.bindings.push_back({"pg_tr_xi", LoopAnnotation::GPUThread, false});
    tst.bindings.push_back({"pg_tr_yi", LoopAnnotation::GPUThread, false});
    tst.bindings.push_back({"pg_tr_xo", LoopAnnotation::GPUBlock, false});

    std::vector<std::string> extra_dims;
    for (size_t d = 1; d < node.root_bounds.size(); ++d) {
        if (static_cast<int>(d) != dim_x && static_cast<int>(d) != dim_y) {
            extra_dims.push_back(node.root_bounds[d].var);
            tst.reorder_vars.push_back(node.root_bounds[d].var);
        }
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
    tile_anchor_out = "pg_tr_xo";
    return tst;
}

void decide_transpose_tile_staging(const DecisionCursor &cursor, const ResidencyWalkState &st,
                                   const FuncNode &node, const FuncScheduleSpec &orig) {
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
        const FuncNode *cand_p = edge_producer_node(ctx.dag, ef);
        const FuncScheduleSpec *cand_ps = cand_p ? cursor.spec_for(*cand_p) : nullptr;
        if (!cand_p || !cand_ps || is_extern_func(*cand_p) ||
            cand_ps->has_lock(ScheduleLock::Placement) ||
            cand_ps->has_lock(ScheduleLock::Storage) ||
            has_staging(*cand_ps, StagingKind::WrapEdge)) {
            continue;
        }
        if (cand_ps->placement == PlacementKind::ComputeRoot ||
            cand_ps->placement == PlacementKind::ComputeInline ||
            (cand_p->is_wrapper && cand_p->producers.empty())) {
            crossed_ef = &ef;
            pnode = cand_p;
            pspec = cand_ps;
            break;
        }
    }
    if (!crossed_ef || !pnode || !pspec) {
        return;
    }

    const int cross_dim = crossed_ef->relation.dims[0].var_ordinal;
    if (cross_dim < 1 || static_cast<size_t>(cross_dim) >= node.root_bounds.size()) {
        return;
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const ExecutionHierarchy &hierarchy = st.hierarchy;
    const bool has_simt = hierarchy.has_simt_workgroups();
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const int nat_vec = (std::max)(2, natural_vector_lanes(node, hw));
    const int cache_line_bytes = (std::max)(32, hw.cache_hierarchy.cache_line_bytes);
    const uint64_t tier_cap = hierarchy.has_shared_scratchpad() ? st.shared_budget : st.stack_budget;
    const double max_sq_d = std::sqrt(static_cast<double>(
        (std::max<uint64_t>)(16, tier_cap / static_cast<uint64_t>(2 * elem_bytes))));
    int max_tile = floor_pow2_int((std::max)(nat_vec, static_cast<int>(max_sq_d)));
    if (has_simt) {
        const int max_wg = (std::max)(64, hierarchy.max_workgroup_threads);
        while (max_tile > 8 && max_tile * max_tile > max_wg) {
            max_tile >>= 1;
        }
        max_tile = (std::min)(max_tile, 32);
    } else {
        max_tile = (std::min)(max_tile, 64);
    }
    const int lo_tile = has_simt ? (std::min)(8, max_tile) : next_power_of_two_int(nat_vec);
    const int line_tile = next_power_of_two_int((std::max)(1, cache_line_bytes / elem_bytes));
    const int sq_t = std::clamp(line_tile, lo_tile, (std::max)(lo_tile, max_tile));

    const int64_t ext0 = node.root_bounds[0].extent_est;
    const int64_t ext_cross = node.root_bounds[cross_dim].extent_est;
    if (ext_cross < (has_simt ? 8 : nat_vec)) {
        return;
    }

    const bool small_channel_d0 = (ext0 >= 1 && ext0 < nat_vec && node.root_bounds[0].is_constant &&
                                   node.root_bounds.size() >= 3);
    int dim_x = 0;
    int dim_y = cross_dim;
    int tx_used = sq_t;
    int ty_used = sq_t;
    int gpu_bx = sq_t;
    int gpu_by = sq_t;

    if (!small_channel_d0) {
        if (ext0 < (has_simt ? 8 : nat_vec)) {
            return;
        }
        tx_used =
            (std::min)(sq_t, floor_pow2_int(static_cast<int>((std::min<int64_t>)(ext0, 1024))));
        ty_used =
            (std::min)(sq_t,
                       floor_pow2_int(static_cast<int>((std::min<int64_t>)(ext_cross, 1024))));
        if (!has_simt && tx_used < nat_vec) {
            tx_used = nat_vec;
        }
        if (ty_used < 4) {
            return;
        }
        if (has_simt) {
            gpu_bx = tx_used;
            gpu_by = ty_used;
        }
    } else {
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
        dim_x = cross_dim;
        dim_y = other_dim;
        const int64_t ext_other = node.root_bounds[other_dim].extent_est;
        const int max_sub_t = floor_pow2_int(
            (std::max)(nat_vec,
                       static_cast<int>(std::sqrt(static_cast<double>(
                           (std::max<uint64_t>)(16, tier_cap / static_cast<uint64_t>(
                                                                   2 * elem_bytes * ext0)))))));
        tx_used =
            (std::min)({sq_t, max_sub_t,
                        floor_pow2_int(static_cast<int>((std::min<int64_t>)(ext_cross, 1024)))});
        ty_used =
            (std::min)({sq_t, max_sub_t,
                        floor_pow2_int(static_cast<int>((std::min<int64_t>)(ext_other, 1024)))});
        if (!has_simt && tx_used < nat_vec) {
            tx_used = nat_vec;
        }
        if (ty_used < 2) {
            return;
        }
        if (has_simt) {
            gpu_bx = (std::min)(tx_used, 32);
            gpu_by = (std::min)(ty_used, (std::max)(2, hierarchy.max_workgroup_threads / gpu_bx));
            tx_used = gpu_bx;
            ty_used = gpu_by;
        }
    }

    std::string tile_anchor_var;
    StageScheduleSpec tst =
        build_transpose_stage_plan(node, ctx, hierarchy, nat_vec, dim_x, dim_y, small_channel_d0,
                                   tx_used, ty_used, tile_anchor_var);

    std::vector<int64_t> pbox;
    uint64_t box_bytes = 0;
    if (!compute_staged_box_at_loop(ctx, *pnode, node, tst, tile_anchor_var, tier_cap, pbox,
                                    box_bytes)) {
        return;
    }

    FuncScheduleSpec node_scratch = orig;
    node_scratch.stages[0] = tst;
    node_scratch.tile_x = tx_used;
    node_scratch.tile_y = ty_used;

    StagingSpec wrap = build_edge_staging_spec(
        ctx, *pnode, pspec->placement, node, node_scratch, {node.name}, tile_anchor_var, pbox,
        box_bytes, hierarchy.fast_tile_memory_type(),
        /*adapt_gpu_threads=*/has_simt, /*override_gpu_bx=*/gpu_bx, /*override_gpu_by=*/gpu_by);
    if (wrap.align_modulus <= 0) {
        const int raw_align = compute_coprime_stride_modulus(
            *pnode, pbox, hierarchy.fast_tile_tier, (std::max)(1, wrap.vec_lanes), ctx.hw_model,
            ctx.tuning.grammar);
        if (raw_align > 1) {
            wrap.align_modulus = raw_align;
        }
    }
    if (!hierarchy.has_shared_scratchpad()) {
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
    cursor.emit("StageOperand:TransposeTile", node, node.subgraph_id, strided_gain,
                "tiled crossed-stride transpose " + node.name + " into " + std::to_string(tx_used) +
                    "x" + std::to_string(ty_used) + " tiles and staged " + pnode->name + " in " +
                    fast_tile_mem_label(hierarchy) + " with unit-stride IO",
                std::move(edits), /*clear_compute_with=*/true,
                ScheduleLock::Storage | ScheduleLock::Stages, {node.name, pnode->name});
}

void emit_coupled_rvar_cone_edits(const DecisionCursor &cursor, const ResidencyWalkState &st,
                                  const FuncNode &pnode, const FuncNode &cnode,
                                  const std::string &rvar_loop, const std::vector<int64_t> &pbox,
                                  uint64_t slice_bytes, std::vector<EditOp> cone_edits,
                                  std::set<std::string> cone_mutated) {
    const TacticContext &ctx = cursor.ctx;
    uint64_t cone_bytes = slice_bytes;
    struct ConeWorkItem {
        int idx;
        std::vector<int64_t> box;
        uint64_t materialized_bytes;
    };
    std::vector<ConeWorkItem> worklist = {{pnode.topo_index, pbox, slice_bytes}};
    FuncBitSet visited(ctx.dag.nodes.size());
    visited.set(pnode.topo_index);
    bool added_upstream = false;
    int materialized_upstream_count = 0;

    while (!worklist.empty()) {
        const ConeWorkItem cur = worklist.back();
        worklist.pop_back();
        const FuncNode &cur_n = ctx.dag.nodes[cur.idx];
        detail::for_each_direct_producer_id(ctx.dag, cur_n, [&](FuncId pid) {
            const FuncNode *up_n = ctx.dag.node_at(pid);
            if (!up_n || up_n->is_output || is_extern_func(*up_n) ||
                (up_n->is_wrapper && up_n->producers.empty()) || up_n->consumers.size() != 1 ||
                visited.test(pid)) {
                return;
            }
            visited.set(pid);
            const FuncScheduleSpec *up_spec = cursor.spec_for(*up_n);
            if (!up_spec || up_spec->has_lock(ScheduleLock::Placement)) {
                return;
            }
            const std::vector<int64_t> up_box =
                compute_exact_producer_box_extents(ctx.dag, *up_n, cur_n, cur.box);
            if (is_zero_alu_alias(ctx.dag, *up_n) && can_inline_func(*up_n)) {
                if (up_spec->placement != PlacementKind::ComputeInline) {
                    cone_edits.push_back(PlaceInlineOp{up_n->topo_index});
                    cone_mutated.insert(up_n->name);
                    added_upstream = true;
                }
                worklist.push_back({up_n->topo_index, up_box, cur.materialized_bytes});
                return;
            }
            if (up_spec->placement == PlacementKind::ComputeInline) {
                const int64_t up_area = max_outgoing_stencil_span(ctx.dag, *up_n, 0) *
                                        max_outgoing_stencil_span(ctx.dag, *up_n, 1) *
                                        max_outgoing_stencil_span(ctx.dag, *up_n, 2);
                const bool stage_inlined_boundary =
                    !st.hierarchy.has_shared_scratchpad() &&
                    (up_n->has_boundary_clamp_select ||
                     up_area >= ctx.tuning.tactics.multi_consumer_stencil_min_area) &&
                    !up_n->producers.empty();
                if (!stage_inlined_boundary) {
                    worklist.push_back({up_n->topo_index, up_box, cur.materialized_bytes});
                    return;
                }
            } else if (up_spec->placement != PlacementKind::ComputeRoot) {
                return;
            }
            const uint64_t up_bytes = compute_box_bytes(*up_n, up_box);
            const bool shared_scratch = st.hierarchy.has_shared_scratchpad();
            const bool fits_tier =
                (up_bytes > 0) &&
                (shared_scratch ? (cur.materialized_bytes + up_bytes <= st.rvar_tier_budget) :
                                  (cone_bytes + up_bytes <= st.rvar_tier_budget));
            if (!fits_tier) {
                return;
            }

            const MemoryType up_mem =
                shared_scratch ? MemoryType::GPUShared :
                                 (up_bytes <= st.stack_budget ? MemoryType::Stack : MemoryType::Auto);
            cone_edits.push_back(make_compute_at_op(
                up_n->topo_index, cnode.name, rvar_loop, up_mem, /*hoist_storage=*/false,
                /*retile_after=*/!shared_scratch, /*retile_gpu_shared=*/shared_scratch,
                FusionDepth::OuterTileComputeAt, up_box));

            cone_bytes = shared_scratch ? (std::max)(cone_bytes, cur.materialized_bytes + up_bytes) :
                                          (cone_bytes + up_bytes);
            cone_mutated.insert(up_n->name);
            added_upstream = true;
            ++materialized_upstream_count;
            if (shared_scratch && materialized_upstream_count == 1) {
                cursor.emit("StageOperand:CoupledRVarCone", pnode, cnode.subgraph_id,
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
        });
    }
    if (added_upstream) {
        cursor.emit("StageOperand:CoupledRVarCone", pnode, cnode.subgraph_id,
                    tier_staging_delta_ns(ctx, cone_bytes, 4.0) +
                        materialization_delta_ns(ctx, pnode.estimated_root_bytes, 0.75),
                    "fused coupled RVar producer cone (" +
                        format_bytes(static_cast<double>(cone_bytes)) + " total slice) at " +
                        cnode.name + "." + rvar_loop + " in " + fast_tile_mem_label(st.hierarchy),
                    std::move(cone_edits), /*clear_compute_with=*/false,
                    ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages,
                    std::move(cone_mutated));
    }
}

bool emit_rvar_slice_for_loop(const DecisionCursor &cursor, const ResidencyWalkState &st,
                              const FuncNode &pnode, const FuncScheduleSpec &pspec,
                              const FuncNode &cnode, const FuncScheduleSpec &cspec,
                              const StageScheduleSpec &cst, const std::string &rvar_loop,
                              bool is_raw_wrapper, bool direct_rvar_edge) {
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

    const bool shared_scratch = st.hierarchy.has_shared_scratchpad();
    const MemoryType mem =
        shared_scratch ? MemoryType::GPUShared :
                         (slice_bytes <= st.stack_budget ? MemoryType::Stack : MemoryType::Auto);
    if (is_raw_wrapper) {
        if (!shared_scratch && slice_bytes > st.stack_budget) {
            return false;
        }
        StagingSpec wrap = build_edge_staging_spec(ctx, pnode, pspec.placement, cnode, cspec,
                                                   {cnode.name}, rvar_loop, pbox, slice_bytes, mem);
        const char *mem_lbl = staging_mem_label(wrap, st.hierarchy);
        cursor.emit("StageOperand:RVarSlice", pnode, cnode.subgraph_id,
                    tier_staging_delta_ns(ctx, slice_bytes, 4.0),
                    "staged " + format_bytes(static_cast<double>(slice_bytes)) +
                        " RVar input panel in " + mem_lbl + " at " + cnode.name + "." + rvar_loop,
                    {AddStagingOp{pnode.topo_index, std::move(wrap)}}, /*clear_compute_with=*/false,
                    ScheduleLock::Placement | ScheduleLock::Storage, {pnode.name, cnode.name});
        return true;
    }

    if (!cursor.is_unanchored(pnode)) {
        return false;
    }
    PlaceComputeAtOp place_op =
        make_compute_at_op(pnode.topo_index, cnode.name, rvar_loop, mem, /*hoist_storage=*/false,
                           /*retile_after=*/!shared_scratch, /*retile_gpu_shared=*/shared_scratch,
                           FusionDepth::OuterTileComputeAt, pbox);
    place_op.clear_bound_extents = !direct_rvar_edge;
    std::vector<EditOp> edits{std::move(place_op)};
    if (direct_rvar_edge && !pspec.has_lock(ScheduleLock::Storage)) {
        edits.push_back(make_bounds_op(
            pnode.topo_index,
            make_sliced_extents(pnode, pbox, ctx.tuning.tactics.rvar_slice_max_bound_extent)));
    }

    const std::set<std::string> base_mut{pnode.name, cnode.name};
    cursor.emit("StageOperand:RVarSlice", pnode, cnode.subgraph_id,
                tier_staging_delta_ns(ctx, slice_bytes, 3.0) +
                    materialization_delta_ns(ctx, pnode.estimated_root_bytes, 0.5),
                "fused RVar-bound producer (" + format_bytes(static_cast<double>(slice_bytes)) +
                    " slice) at " + cnode.name + "." + rvar_loop + " in " +
                    fast_tile_mem_label(st.hierarchy),
                edits, /*clear_compute_with=*/false,
                ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages, base_mut);

    emit_coupled_rvar_cone_edits(cursor, st, pnode, cnode, rvar_loop, pbox, slice_bytes,
                                 std::move(edits), base_mut);
    return true;
}

void decide_rvar_slice_staging(const DecisionCursor &cursor, ResidencyWalkState &st,
                               const FuncNode &pnode, const FuncScheduleSpec &pspec) {
    const TacticContext &ctx = cursor.ctx;
    if (st.rvar_slice_count >= ctx.tuning.tactics.rvar_slice_max_producers || pnode.is_output ||
        pnode.consumers.empty() || pspec.has_lock(ScheduleLock::Placement)) {
        return;
    }
    const bool is_raw_wrapper = pnode.is_wrapper && pnode.producers.empty();
    if ((!is_raw_wrapper && (pspec.placement == PlacementKind::ComputeInline ||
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
    const FuncNode &cnode = ctx.dag.nodes[target_cidx];
    if (ctx.target_subgraph_id >= 0 && cnode.subgraph_id != ctx.target_subgraph_id &&
        pnode.subgraph_id != ctx.target_subgraph_id) {
        return;
    }
    const FuncScheduleSpec *cspec = cursor.spec_for(cnode);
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
    if (const std::string outer_rv =
            find_serial_rvar_loop(cnode, ctx.trace, *cst, /*from_outer=*/true);
        !outer_rv.empty()) {
        candidate_rvars.push_back(outer_rv);
    }
    if (st.hierarchy.has_shared_scratchpad()) {
        if (const std::string inner_rv =
                find_serial_rvar_loop(cnode, ctx.trace, *cst, /*from_outer=*/false);
            !inner_rv.empty() && (candidate_rvars.empty() || candidate_rvars.front() != inner_rv)) {
            candidate_rvars.push_back(inner_rv);
        }
    }
    bool any_emitted = false;
    for (const std::string &rvar_loop : candidate_rvars) {
        any_emitted |= emit_rvar_slice_for_loop(cursor, st, pnode, pspec, cnode, *cspec, *cst,
                                                rvar_loop, is_raw_wrapper, direct_rvar_edge);
    }
    if (any_emitted) {
        ++st.rvar_slice_count;
    }
}

void decide_external_gather_staging(const DecisionCursor &cursor, ResidencyWalkState &st,
                                    const FuncNode &pnode, const FuncScheduleSpec &pspec) {
    const TacticContext &ctx = cursor.ctx;
    if (st.ext_gather_count >= ctx.tuning.tactics.external_gather_max_producers ||
        pnode.is_output || pnode.consumers.empty() ||
        pspec.placement != PlacementKind::ComputeRoot || pspec.has_lock(ScheduleLock::Placement) ||
        has_staging(pspec, StagingKind::WrapEdge)) {
        return;
    }
    bool emitted_gather = false;
    detail::for_each_direct_consumer_id(ctx.dag, pnode, [&](FuncId cid) {
        if (emitted_gather) {
            return;
        }
        const FuncNode *cnode = ctx.dag.node_at(cid);
        if (!cnode ||
            (ctx.target_subgraph_id >= 0 && cnode->subgraph_id != ctx.target_subgraph_id &&
             pnode.subgraph_id != ctx.target_subgraph_id)) {
            return;
        }
        const FuncScheduleSpec *cspec = cursor.spec_for(*cnode);
        if (!cspec || cspec->placement != PlacementKind::ComputeRoot || cspec->stages.empty()) {
            return;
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
            return;
        }
        const StageScheduleSpec *cst = find_stage_spec(*cspec, *read_stages.begin());
        if (cst == nullptr) {
            return;
        }
        const SimulatedStage sim = simulate_stage_loops(*cnode, ctx.trace, *cst);
        const std::string anchor_var = find_simulated_loop(
            sim, st.hierarchy.grid_annotation, /*from_outer=*/!st.hierarchy.has_simt_workgroups());
        std::vector<int64_t> pbox;
        uint64_t box_bytes = 0;
        if (!compute_staged_box_at_loop(ctx, pnode, *cnode, *cst, anchor_var, st.ext_gather_cap,
                                        pbox, box_bytes)) {
            return;
        }

        StagingSpec wrap = build_edge_staging_spec(
            ctx, pnode, pspec.placement, *cnode, *cspec, {cnode->name}, anchor_var, pbox, box_bytes,
            st.hierarchy.fast_tile_memory_type(), /*adapt_gpu_threads=*/false);
        cursor.emit("StageOperand:ExternalGather", pnode, cnode->subgraph_id,
                    tier_staging_delta_ns(ctx, box_bytes, 3.0),
                    "staged coarse/gathered " + format_bytes(static_cast<double>(box_bytes)) +
                        " external brick in " + fast_tile_mem_label(st.hierarchy) + " via .in(" +
                        cnode->name + ") at " + cnode->name + "." + anchor_var,
                    {AddStagingOp{pnode.topo_index, std::move(wrap)}}, /*clear_compute_with=*/false,
                    ScheduleLock::Placement | ScheduleLock::Storage, {pnode.name, cnode->name});
        ++st.ext_gather_count;
        emitted_gather = true;
    });
}

ScopeTilePlan make_register_stage_plan(const ExecutionHierarchy &hierarchy,
                                       const FuncScheduleSpec &spec, int init_bx, int init_by) {
    ScopeTilePlan plan = ScopeTilePlan::for_hierarchy(hierarchy);
    plan.workgroup_x = init_bx;
    plan.workgroup_y = init_by;
    std::tie(plan.workgroup_x, plan.workgroup_y) = extract_effective_gpu_threads(spec, plan);
    plan.stage_rvar_in_fast_tile = true;
    return plan;
}

void decide_double_stage_register(const DecisionCursor &cursor, const FuncNode &node,
                                  const FuncScheduleSpec &orig) {
    const TacticContext &ctx = cursor.ctx;
    const ExecutionHierarchy &hierarchy = ctx.hw_model.hierarchy;
    if (!hierarchy.has_shared_scratchpad() ||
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
        const FuncNode *cnode = cursor.node_by_name(vn.consumer_funcs[0]);
        const FuncScheduleSpec *cspec = cnode ? cursor.spec_for(*cnode) : nullptr;
        if (!cnode || !cspec || cspec->stages.empty()) {
            continue;
        }
        std::vector<int64_t> c_outer_box;
        if (!cspec->bound_extents.empty()) {
            for (const BoundExtentSpec &be : cspec->bound_extents) {
                c_outer_box.push_back(be.extent);
            }
        } else {
            c_outer_box = root_extents_box(*cnode);
        }
        const ScopeTilePlan plan = make_register_stage_plan(
            hierarchy, *cspec, vn.bx > 0 ? vn.bx : ctx.tuning.tactics.clone_block_x,
            vn.by > 0 ? vn.by : ctx.tuning.tactics.clone_block_y);

        StagingSpec upgraded = vn;
        try_attach_register_load_stage_in(ctx.dag, node, *cnode, *cspec, c_outer_box, plan,
                                          ctx.tuning.grammar, upgraded);
        if (!upgraded.stage_loads_in_registers) {
            continue;
        }
        const std::string reg_var = upgraded.reg_compute_at_var;
        cursor.emit("StageOperand:DoubleStageRegister", node, cnode->subgraph_id,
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
    const FuncNode *hnode = cursor.node_by_name(orig.compute_at_func);
    const FuncScheduleSpec *hspec = hnode ? cursor.spec_for(*hnode) : nullptr;
    if (!hnode || !hspec || hspec->stages.empty() || hspec->unroll_factor < 4) {
        return;
    }
    const auto hfp =
        compute_loop_footprint(*hnode, ctx.trace, hspec->stages[0], orig.compute_at_var);
    if (!hfp.has_value()) {
        return;
    }
    const ScopeTilePlan plan = make_register_stage_plan(
        hierarchy, *hspec, ctx.tuning.tactics.shared_merge_block_x,
        ctx.tuning.tactics.shared_merge_block_y);

    StagingSpec reg_in;
    reg_in.kind = StagingKind::WrapEdge;
    reg_in.anchor_func = hnode->name;
    reg_in.compute_at_var = orig.compute_at_var;
    reg_in.memory_type = MemoryType::Register;
    reg_in.bx = plan.workgroup_x;
    reg_in.by = plan.workgroup_y;
    try_attach_register_load_stage_in(ctx.dag, node, *hnode, *hspec, hfp->pure_box, plan,
                                      ctx.tuning.grammar, reg_in);
    if (!reg_in.stage_loads_in_registers) {
        return;
    }
    const std::string reg_at_var = reg_in.compute_at_var;
    cursor.emit("StageOperand:DoubleStageRegister", node, hnode->subgraph_id,
                -0.08 * stage_est_ns(ctx, *hnode),
                "added per-thread register load staging (.in()) on GPUShared tile at " +
                    hnode->name + "." + reg_at_var,
                {AddStagingOp{node.topo_index, std::move(reg_in)}},
                /*clear_compute_with=*/false, ScheduleLock::Storage, {node.name, hnode->name});
}

void emit_async_shared_copy_groups(const DecisionCursor &cursor, const ResidencyWalkState &st) {
    const TacticContext &ctx = cursor.ctx;
    if (st.async_by_anchor.empty()) {
        return;
    }
    ScopeTilePlan async_plan = ScopeTilePlan::for_hierarchy(ctx.hw_model.hierarchy);
    async_plan.use_async_copy_engine = true;
    for (const auto &[key, items] : st.async_by_anchor) {
        const FuncNode *anchor = cursor.node_by_name(key.first);
        if (!anchor || items.empty()) {
            continue;
        }
        std::vector<EditOp> edits;
        std::set<std::string> mutated;
        uint64_t async_bytes = 0;
        for (const auto &[idx, si] : items) {
            const FuncNode &node = ctx.dag.nodes[idx];
            const FuncScheduleSpec &fs = cursor.base.funcs[idx];
            if (si >= fs.stagings.size()) {
                continue;
            }
            StagingSpec upgraded = fs.stagings[si];
            try_upgrade_to_gpu_shared_async(node, *anchor, fs.placement, root_extents_box(node),
                                            ctx.target, async_plan, ctx.tuning.grammar, upgraded);
            if (upgraded.memory_type == MemoryType::GPUSharedAsync) {
                async_bytes += upgraded.est_bytes;
                edits.push_back(AddStagingOp{idx, std::move(upgraded), /*replace_matching=*/true});
                mutated.insert(node.name);
            }
        }
        if (!edits.empty()) {
            const double overlap_frac =
                1.0 - std::clamp(ctx.tuning.pruner.async_staging_overlap_discount, 0.5, 0.99);
            const double delta = -overlap_frac *
                                 static_cast<double>((std::max)(uint64_t{256}, async_bytes)) /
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
        const FuncNode &cnode = ctx.dag.nodes[ci];
        if (is_extern_func(cnode) || cnode.stages.size() != 1 || !cnode.stages[0].is_pure ||
            cnode.root_bounds.size() != 2) {
            continue;
        }
        const FuncScheduleSpec *cspec = base_tree.spec_for(cnode);
        if (!cspec || cspec->placement != PlacementKind::ComputeRoot ||
            cspec->has_lock(ScheduleLock::Stages)) {
            continue;
        }
        for (const EdgeFootprint &ef : cnode.incoming_edges) {
            const FuncNode *cand_p = edge_producer_node(ctx.dag, ef);
            if (!cand_p) {
                continue;
            }
            const FuncScheduleSpec *ps = base_tree.spec_for(*cand_p);
            if (ps && ps->placement == PlacementKind::ComputeInline &&
                cand_p->producers.size() == 1) {
                cand_p = !cand_p->producer_indices.empty() ?
                             ctx.dag.node_at(cand_p->producer_indices[0]) :
                             ctx.dag.find_node(cand_p->producers[0]);
                ps = cand_p ? base_tree.spec_for(*cand_p) : nullptr;
            }
            if (!cand_p || !ps || ps->placement != PlacementKind::ComputeRoot ||
                ps->has_lock(ScheduleLock::Storage) || cand_p->root_bounds.size() != 2 ||
                cand_p->consumers.size() != 1) {
                continue;
            }
            const std::vector<int64_t> ebox =
                compute_exact_producer_box_extents(ctx.dag, *cand_p, cnode, unit_box);
            const int64_t sx = ebox.size() >= 1 ? (std::max<int64_t>)(1, ebox[0]) : 1;
            const int64_t sy = ebox.size() >= 2 ? (std::max<int64_t>)(1, ebox[1]) : 1;
            if (sx * sy >= min_stencil_area) {
                edges.push_back(
                    StencilChainEdge{cand_p->topo_index, cnode.topo_index, sx - 1, sy - 1});
                break;
            }
        }
    }
    return edges;
}

std::pair<int, int> compute_chain_eff_block(const std::vector<StencilChainEdge> &chain_edges,
                                            int load_bx, int load_by, int coarsen,
                                            bool shrink_halo_x) {
    int64_t max_hx = 0;
    int64_t max_hy = 0;
    for (const StencilChainEdge &e : chain_edges) {
        max_hx = (std::max)(max_hx, e.halo_x);
        max_hy = (std::max)(max_hy, e.halo_y);
    }
    const int eff_bx = (shrink_halo_x && max_hx > 0 && (max_hx % coarsen) == 0 &&
                        (load_bx * coarsen - max_hx) >= coarsen * 2) ?
                           static_cast<int>((load_bx * coarsen - max_hx) / coarsen) :
                           load_bx;
    const int eff_by =
        (max_hy > 0 && (max_hy % coarsen) == 0 && (load_by * coarsen - max_hy) >= coarsen * 2) ?
            static_cast<int>((load_by * coarsen - max_hy) / coarsen) :
            load_by;
    return {eff_bx, eff_by};
}

void emit_gpu_chain_staging_for_shape(const DecisionCursor &cursor, const Subgraph &sg,
                                      const std::vector<StencilChainEdge> &chain_edges, int load_bx,
                                      int load_by, int coarsen, uint64_t cap, size_t min_edges,
                                      bool shrink_halo_x) {
    const TacticContext &ctx = cursor.ctx;
    const auto [eff_bx, eff_by] =
        compute_chain_eff_block(chain_edges, load_bx, load_by, coarsen, shrink_halo_x);

    ScopeTilePlan plan = ScopeTilePlan::for_hierarchy(ctx.hw_model.hierarchy);
    plan.workgroup_x = eff_bx;
    plan.workgroup_y = eff_by;
    plan.micro_x = coarsen;
    plan.micro_y = coarsen;
    plan.stage_rvar_in_fast_tile = true;
    plan.allow_round_up_outer = (ctx.dag.subgraphs.size() == 1);
    plan.lattice_level = FusionDepth::AllRoot;

    std::vector<EditOp> sh_edits;
    std::vector<EditOp> reg_edits;
    std::set<std::string> mutated;
    size_t sh_count = 0;
    size_t reg_count = 0;
    uint64_t total_staged_bytes = 0;

    auto append_chain_stage = [](int idx, const FuncScheduleSpec &s, std::vector<EditOp> &dst) {
        append_stage_plan_ops(idx, s, dst);
        dst.push_back(SetNeverPartitionOp{idx, true});
    };

    if (!chain_edges.empty()) {
        const int entry_idx = chain_edges.front().prod_idx;
        const FuncNode &entry_node = ctx.dag.nodes[entry_idx];
        const FuncScheduleSpec *es_orig = cursor.spec_for(entry_node);
        if (es_orig && !es_orig->has_lock(ScheduleLock::Stages)) {
            FuncScheduleSpec scratch = *es_orig;
            apply_stage_schedules(scratch, entry_node, ctx.trace, ctx.target, ctx.hw_model, plan,
                                  ctx.tuning.grammar);
            append_chain_stage(entry_idx, scratch, sh_edits);
            reg_edits = sh_edits;
        }
    }

    for (const StencilChainEdge &edge : chain_edges) {
        const FuncNode &pnode = ctx.dag.nodes[edge.prod_idx];
        const FuncNode &cnode = ctx.dag.nodes[edge.cons_idx];
        const FuncScheduleSpec *cs_orig = cursor.spec_for(cnode);
        if (!cs_orig) {
            continue;
        }
        FuncScheduleSpec cs_scratch = *cs_orig;
        apply_stage_schedules(cs_scratch, cnode, ctx.trace, ctx.target, ctx.hw_model, plan,
                              ctx.tuning.grammar);
        if (cs_scratch.stages.empty()) {
            continue;
        }
        const SimulatedStage sim = simulate_stage_loops(cnode, ctx.trace, cs_scratch.stages[0]);
        const std::string outer_var =
            find_simulated_loop(sim, ctx.hw_model.hierarchy.grid_annotation, false);
        std::vector<int64_t> pbox;
        std::vector<int64_t> cons_box;
        uint64_t box_bytes = 0;
        if (!compute_staged_box_at_loop(ctx, pnode, cnode, cs_scratch.stages[0], outer_var, cap,
                                        pbox, box_bytes, &cons_box)) {
            continue;
        }

        append_chain_stage(edge.cons_idx, cs_scratch, sh_edits);
        append_chain_stage(edge.cons_idx, cs_scratch, reg_edits);

        StagingSpec wrap = build_edge_staging_spec(
            ctx, pnode, PlacementKind::ComputeRoot, cnode, cs_scratch, {cnode.name}, outer_var,
            pbox, box_bytes, MemoryType::GPUShared, /*adapt_gpu_threads=*/true,
            /*override_gpu_bx=*/load_bx, /*override_gpu_by=*/load_by);
        const int row_quantum = (std::max)(1, load_bx * (std::max)(1, wrap.vec_lanes));
        if (!pbox.empty() && pbox[0] > 0 && (pbox[0] % row_quantum) == 0) {
            wrap.align_modulus = 0;
        }
        if (pbox.size() >= 2 && wrap.by >= 2 && pbox[1] > wrap.by && (pbox[1] % wrap.by) == 0 &&
            (pbox[1] / wrap.by) <= ctx.tuning.grammar.max_register_tile_dim) {
            wrap.unroll_outer = static_cast<int>(pbox[1] / wrap.by);
        }
        StagingSpec wrap_reg = wrap;
        try_attach_register_load_stage_in(ctx.dag, pnode, cnode, cs_scratch, cons_box, plan,
                                          ctx.tuning.grammar, wrap_reg);

        sh_edits.push_back(AddStagingOp{edge.prod_idx, std::move(wrap), /*replace_matching=*/true});
        mutated.insert(pnode.name);
        mutated.insert(cnode.name);
        total_staged_bytes += box_bytes;
        ++sh_count;

        if (wrap_reg.stage_loads_in_registers) {
            reg_edits.push_back(
                AddStagingOp{edge.prod_idx, std::move(wrap_reg), /*replace_matching=*/true});
            ++reg_count;
        }
    }

    const FuncNode &sink_node = ctx.dag.nodes[chain_edges.back().cons_idx];
    const double delta = tier_staging_delta_ns(ctx, total_staged_bytes, 4.0);
    if (sh_count >= min_edges) {
        cursor.emit("StageOperand:ChainSharedStaging", sink_node, sg.id, delta,
                    "staged " + std::to_string(sh_count) +
                        " stencil chain edges in GPUShared with " + std::to_string(eff_bx) + "x" +
                        std::to_string(eff_by) + " blocks (" + std::to_string(coarsen) + "x" +
                        std::to_string(coarsen) + " coarsened, " + std::to_string(load_bx) + "x" +
                        std::to_string(load_by) + " load threads)",
                    std::move(sh_edits), /*clear_compute_with=*/false,
                    ScheduleLock::Storage | ScheduleLock::Stages, mutated);
    }
    if (reg_count >= min_edges) {
        cursor.emit("StageOperand:ChainDoubleStageRegister", sink_node, sg.id, delta * 1.15,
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
    if (!st.hierarchy.has_shared_scratchpad()) {
        return;
    }
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const uint64_t cap = (std::min)(st.edge_cap, st.shared_budget);
    const int max_wg =
        (std::max)(ttune.min_gpu_threads_per_block, ctx.hw_model.hierarchy.max_workgroup_threads);
    const size_t min_edges = static_cast<size_t>((std::max)(2, ttune.chain_staging_min_edges));
    const int64_t min_stencil_area =
        static_cast<int64_t>((std::max)(2, ttune.chain_staging_min_stencil_area));
    const int coarsen = (std::max)(1, ttune.chain_staging_coarsen_factor);
    const int warp = (std::max)(1, ctx.hw_model.hierarchy.subgroup_width);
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
        const bool has_partial_shared =
            std::any_of(sg.func_indices.begin(), sg.func_indices.end(), [&](int fi) {
                return fi >= 0 && static_cast<size_t>(fi) < cursor.base.funcs.size() &&
                       cursor.base.funcs[fi].memory_type == MemoryType::GPUShared;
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
            emit_gpu_chain_staging_for_shape(cursor, sg, chain_edges, load_bx, load_by, coarsen,
                                             cap, min_edges,
                                             /*shrink_halo_x=*/true);
            const auto [shrunk_bx, shrunk_by] =
                compute_chain_eff_block(chain_edges, load_bx, load_by, coarsen, true);
            if (shrunk_bx != load_bx && ((shrunk_bx * shrunk_by) % warp) != 0) {
                emit_gpu_chain_staging_for_shape(cursor, sg, chain_edges, load_bx, load_by, coarsen,
                                                 cap, min_edges,
                                                 /*shrink_halo_x=*/false);
            }
        }
    }
}

std::vector<std::string> move_dim_innermost(const std::vector<std::string> &vars,
                                            size_t target_dim) {
    std::vector<std::string> order;
    order.reserve(vars.size());
    order.push_back(vars[target_dim]);
    for (size_t d = 0; d < vars.size(); ++d) {
        if (d != target_dim) {
            order.push_back(vars[d]);
        }
    }
    return order;
}

void decide_cegar_reorder_storage(const DecisionCursor &cursor, const FuncNode &node) {
    const TacticContext &ctx = cursor.ctx;
    const FuncProfileMetrics metrics = lookup_func_metrics(ctx, node.name);
    const FuncScheduleSpec *orig = cursor.spec_for(node);
    if (orig == nullptr) {
        return;
    }
    const double strided_gain =
        -(1.0 - 1.0 / (std::max)(1.05, ctx.hw_model.costs.strided_simd_penalty)) *
        stage_est_ns(ctx, node);

    if (metrics.gathers + metrics.scatters > 0 && orig->placement != PlacementKind::ComputeInline &&
        !orig->stages.empty() && !node.stages.empty() && node.stages[0].pure_dims.size() >= 2) {
        if (!node.is_output && !node.is_extern && !node.is_structural_cut &&
            node.root_bounds.size() >= 2 && !orig->has_lock(ScheduleLock::Storage)) {
            const std::string &d0 = node.root_bounds[0].var;
            if (!orig->storage_order.empty() && orig->storage_order[0] != d0) {
                propose_storage_layout_func(
                    cursor.out, "ReorderStorage:GatherScatterLayout", node, {}, "", 0,
                    /*reset_storage_order=*/true, /*clear_alignment=*/true, strided_gain,
                    "restored planar storage order to improve contiguous gather/scatter access");
            } else {
                std::vector<std::string> rb_vars;
                rb_vars.reserve(node.root_bounds.size());
                for (const DimBound &db : node.root_bounds) {
                    rb_vars.push_back(db.var);
                }
                std::vector<std::string> order =
                    move_dim_innermost(rb_vars, rb_vars.size() >= 3 ? 2 : 1);
                const std::string align_dim = order[0];
                propose_storage_layout_func(cursor.out, "ReorderStorage:GatherScatterLayout", node,
                                            std::move(order), align_dim, 0,
                                            /*reset_storage_order=*/false,
                                            /*clear_alignment=*/false, strided_gain,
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
                auto emit_swap = [&](StageScheduleSpec plan, std::string rationale) {
                    propose_stage_loops_func(cursor.out, "ReorderStorage:GatherScatterLayout", node,
                                             std::move(plan), strided_gain, std::move(rationale),
                                             ScheduleLock::Stages,
                                             /*clear_compute_with=*/true);
                    cursor.out.back().stage = DecisionStage::Residency;
                };
                StageScheduleSpec new_st = st0;
                std::swap(new_st.reorder_vars[0], new_st.reorder_vars[1]);
                if (a0 != LoopAnnotation::Vectorize) {
                    emit_swap(std::move(new_st), "swapped inner loops (" + v0 + ", " + v1 +
                                                     ") to improve gather/scatter locality");
                } else if (a1 == LoopAnnotation::Serial &&
                           !orig->has_lock(ScheduleLock::SplitFactors)) {
                    for (SplitDirective &sp : new_st.splits) {
                        if (sp.inner_var == v1 && !sp.is_rvar) {
                            sp.factor =
                                (std::max)(sp.factor, natural_output_lanes(node, ctx.hw_model));
                            set_loop_annotation(new_st, v0, LoopAnnotation::Serial);
                            set_loop_annotation(new_st, v1, LoopAnnotation::Vectorize);
                            emit_swap(std::move(new_st),
                                      "swapped inner loops (" + v0 + ", " + v1 +
                                          ") and re-vectorized " + v1 +
                                          " to avoid gather/scatter SIMD penalty");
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
    bool emitted_align = false;
    detail::for_each_direct_consumer_id(ctx.dag, node, [&](FuncId cid) {
        if (emitted_align) {
            return;
        }
        const FuncNode *cn = ctx.dag.node_at(cid);
        if (!cn || cn->preferred_reuse_lane_dim < 1 ||
            static_cast<size_t>(cn->preferred_reuse_lane_dim) >= p_args.size()) {
            return;
        }
        std::vector<std::string> new_order =
            move_dim_innermost(p_args, static_cast<size_t>(cn->preferred_reuse_lane_dim));
        if (orig->storage_order == new_order) {
            return;
        }
        const std::string inner_dim = new_order[0];
        propose_storage_layout_func(
            cursor.out, "ReorderStorage:AlignStorage", node, std::move(new_order), inner_dim, 0,
            /*reset_storage_order=*/false, /*clear_alignment=*/false, strided_gain,
            "reordered storage so consumer reuse dimension " + inner_dim + " is unit-stride");
        emitted_align = true;
    });
}

}  // namespace

void make_residency_proposals(const TacticContext &ctx, const ScheduleTree &base_tree,
                              std::vector<Proposal> &out) {
    const DecisionCursor cursor{ctx, base_tree, out, ctx.missed_log, DecisionStage::Residency};

    if (ctx.matches_triggers(kStageOperandTriggers)) {
        ResidencyWalkState st(ctx);
        const bool check_async = st.hierarchy.has_shared_scratchpad() &&
                                 ctx.tuning.grammar.enable_gpu_shared_async &&
                                 (find_async_shared_copy_engine(ctx.hw_model.caps) != nullptr ||
                                  !ctx.hw_model.caps.async_copy_units.empty());

        // Single pass over `ctx.dag.nodes` dispatching tier promotion, edge/RVar/gather staging,
        // cp.async collection, and shared->register double-staging.
        for (const FuncNode &node : ctx.dag.nodes) {
            if (is_extern_func(node)) {
                continue;
            }
            const FuncScheduleSpec *orig = cursor.spec_for(node);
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
                    const FuncNode *anchor = cursor.node_by_name(vn.effective_anchor_func());
                    if (anchor &&
                        wrap_edge_supports_async_copy(node, anchor, vn, ctx.hw_model.caps)) {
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
                decide_cegar_reorder_storage(cursor, ctx.dag.nodes[b_idx]);
            }
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
