#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "synthesis/Storage.h"
#include "synthesis/Tiling.h"
#include "util/Format.h"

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

bool wrap_edge_supports_async_copy(const FuncNode &node,
                                   const FuncNode *anchor,
                                   const StagingSpec &vn,
                                   const HardwareCapabilities &caps) {
    if (vn.kind != StagingKind::WrapEdge || vn.memory_type != MemoryType::GPUShared ||
        caps.async_copy_units.empty() || node.num_tuple_elements != 1 ||
        node.has_boundary_clamp_select || is_extern_func(node)) {
        return false;
    }
    const bool is_identity_img =
        !node.stages.empty() && node.stages[0].algebra.branch_folding.is_identity_image_wrapper;
    if (!is_identity_img) {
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

void propose_memory_tier_promotion(const TacticalContext &ctx,
                                   const ScheduleTree &base_tree,
                                   std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    for (const FuncNode &node : ctx.dag.nodes) {
        if (node.is_output || is_extern_func(node)) {
            continue;
        }
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->placement != PlacementKind::ComputeAt ||
            orig->memory_type != MemoryType::Auto || orig->has_lock(ScheduleLock::Storage)) {
            continue;
        }
        const uint64_t bytes = orig->est_l1_bytes;
        if (bytes == 0) {
            continue;
        }
        if (!is_gpu && bytes <= stack_budget && !orig->hoist_storage) {
            ScheduleTree cand = base_tree;
            if (bind_execution_unit(cand, node.topo_index, 0, {}, {}, {}, MemoryType::Stack)) {
                emit_move(out, "StageOperand:MemoryTierPromotion", node.name, std::move(cand),
                          node.subgraph_id, {node.name}, prio,
                          "promoted nested tile buffer (" + format_bytes(static_cast<double>(bytes)) +
                              " <= " + format_bytes(static_cast<double>(stack_budget)) +
                              " stack budget) to MemoryType::Stack",
                          ScheduleLock::Storage);
            }
        } else if (is_gpu && bytes <= shared_budget / 2) {
            ScheduleTree cand = base_tree;
            if (bind_execution_unit(cand, node.topo_index, 0, {}, {}, {}, MemoryType::GPUShared)) {
                emit_move(out, "StageOperand:MemoryTierPromotion", node.name, std::move(cand),
                          node.subgraph_id, {node.name}, prio,
                          "promoted nested GPU tile (" + format_bytes(static_cast<double>(bytes)) +
                              ") to GPUShared memory for cross-thread reuse",
                          ScheduleLock::Storage);
            }
        }
    }
}

void propose_edge_operand_staging(const TacticalContext &ctx,
                                  const ScheduleTree &base_tree,
                                  std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    int staged_count = 0;
    for (const FuncNode &pnode : ctx.dag.nodes) {
        if (staged_count >= ctx.tuning.tactics.external_gather_max_producers) {
            break;
        }
        if (pnode.is_output || is_extern_func(pnode) || pnode.consumers.size() != 1) {
            continue;
        }
        const FuncScheduleSpec *pspec = base_tree.find_func(pnode.name);
        const bool is_gpu_raw_wrap = is_gpu && pnode.is_wrapper && pnode.producers.empty();
        if (!pspec ||
            (pspec->placement != PlacementKind::ComputeRoot && !is_gpu_raw_wrap) ||
            pspec->has_lock(ScheduleLock::Placement) || has_staging(*pspec, StagingKind::WrapEdge)) {
            continue;
        }
        const FuncNode *cnode = ctx.dag.find_node(pnode.consumers[0]);
        if (cnode == nullptr || is_extern_func(*cnode)) {
            continue;
        }
        const FuncScheduleSpec *cspec = base_tree.find_func(cnode->name);
        if (cspec == nullptr || cspec->stages.empty()) {
            continue;
        }
        const FuncNode *anchor_node = cnode;
        const FuncScheduleSpec *anchor_spec = cspec;
        if (cspec->placement != PlacementKind::ComputeRoot) {
            if (!is_gpu_raw_wrap || cspec->placement != PlacementKind::ComputeAt ||
                cspec->compute_at_func.empty()) {
                continue;
            }
            anchor_node = ctx.dag.find_node(cspec->compute_at_func);
            anchor_spec = anchor_node ? base_tree.find_func(anchor_node->name) : nullptr;
            if (!anchor_node || !anchor_spec ||
                anchor_spec->placement != PlacementKind::ComputeRoot ||
                anchor_spec->stages.empty()) {
                continue;
            }
        }

        bool has_reuse = false;
        std::set<int> reading_stages;
        const int64_t min_stencil_span = (std::max<int64_t>)(2, ctx.tuning.tactics.multi_consumer_stencil_min_area);
        for (const EdgeFootprint &ef : cnode->incoming_edges) {
            if (ef.producer_name != pnode.name) {
                continue;
            }
            reading_stages.insert(ef.consumer_stage);
            const int64_t sx = ef.stencil_span_per_dim.size() >= 1 ? ef.stencil_span_per_dim[0] : 1;
            const int64_t sy = ef.stencil_span_per_dim.size() >= 2 ? ef.stencil_span_per_dim[1] : 1;
            const bool has_spatial_reuse = (sx >= 2 || sy >= 2 || ef.is_upsample || ef.is_downsample);
            if (ef.binds_rvar_to_pure_dim || sx >= min_stencil_span || sy >= min_stencil_span) {
                has_reuse = true;
            } else if (ef.call_site_count >= 2 && (!is_gpu || has_spatial_reuse)) {
                // On GPU, disjoint per-pixel channel reads (e.g. `in(x, y, 0..2) -> gray` with
                // spatial span 1x1) have zero cross-thread reuse; staging them in GPUShared wastes
                // shared memory + barriers and pins the consumer at ComputeRoot.
                has_reuse = true;
            } else if (!is_gpu) {
                for (int64_t sp : ef.stencil_span_per_dim) {
                    if (sp >= min_stencil_span) {
                        has_reuse = true;
                    }
                }
            }
        }
        if (!has_reuse || reading_stages.size() != 1) {
            continue;
        }
        const int read_stage = (anchor_node == cnode) ? *reading_stages.begin() : 0;
        const StageScheduleSpec *read_st = find_stage_spec(*anchor_spec, read_stage);
        if (read_st == nullptr) {
            continue;
        }
        const SimulatedStage sim = simulate_stage_loops(*anchor_node, ctx.trace, *read_st);
        if (!sim.valid || sim.inner_to_outer.empty()) {
            continue;
        }
        std::string outer_var;
        std::string inner_var;
        if (is_gpu) {
            for (const SimulatedLoop &sl : sim.inner_to_outer) {
                if (sl.annotation == LoopAnnotation::GPUBlock) {
                    outer_var = sl.var;
                    break;
                }
            }
        } else {
            int par_pos = -1;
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
                    inner_var = sim.inner_to_outer[k].var;
                    break;
                }
            }
        }
        if (outer_var.empty()) {
            continue;
        }
        const std::string at_var = (!is_gpu && !inner_var.empty()) ? inner_var : outer_var;
        // Skip redundant CPU `.in()` copies when the producer is already `ComputeAt` at the
        // exact same consumer loop anchor (copying a local buffer into an identical buffer).
        if (!is_gpu && pspec->placement == PlacementKind::ComputeAt &&
            pspec->compute_at_func == anchor_node->name &&
            pspec->compute_at_var == at_var) {
            continue;
        }
        const auto loop_fp = compute_loop_footprint(*anchor_node, ctx.trace, *read_st, at_var);
        if (!loop_fp.has_value()) {
            continue;
        }
        const std::vector<int64_t> pbox =
            compute_exact_producer_box_extents(ctx.dag, pnode, *anchor_node, loop_fp->pure_box);
        const uint64_t box_bytes = compute_box_bytes(pnode, pbox);
        const uint64_t hw_shared =
            ctx.hw_model.raw_profile.gpu.threadgroup_memory_bytes > 0 ?
                ctx.hw_model.raw_profile.gpu.threadgroup_memory_bytes :
                shared_budget;
        const uint64_t cap = is_gpu ? hw_shared : stack_budget;
        if (box_bytes == 0 || box_bytes > cap) {
            continue;
        }

        StagingSpec wrap = build_edge_staging_spec(
            ctx, pnode, pspec->placement, *anchor_node, *anchor_spec, {cnode->name}, at_var,
            pbox, box_bytes, is_gpu ? MemoryType::GPUShared : MemoryType::Stack);
        const bool is_async = (wrap.memory_type == MemoryType::GPUSharedAsync);

        ScheduleTree cand = base_tree;
        if (wrap_stage_edge(cand, ctx.dag, pnode.topo_index, std::move(wrap))) {
            emit_move(out, "StageOperand:EdgeOperand", pnode.name, std::move(cand),
                      cnode->subgraph_id, {pnode.name, cnode->name}, prio,
                      "staged reused " + format_bytes(static_cast<double>(box_bytes)) +
                          " operand tile in " +
                          (is_async ? std::string("GPUSharedAsync") :
                           is_gpu   ? std::string("GPUShared") :
                                      std::string("Stack")) +
                          " via .in(" + cnode->name + ") at " + anchor_node->name + "." + at_var,
                      ScheduleLock::Placement | ScheduleLock::Storage);
            ++staged_count;
        }
    }
}

// Stages `pnode` (and recursively its private single-consumer upstream cone) inside the serial
// `rvar_loop` of consumer `cnode` when the sliced footprint fits `tier_budget`.
bool emit_rvar_slice_for_loop(const TacticalContext &ctx,
                              const ScheduleTree &base_tree,
                              const FuncNode &pnode,
                              const FuncScheduleSpec &pspec,
                              const FuncNode &cnode,
                              const FuncScheduleSpec &cspec,
                              const StageScheduleSpec &cst,
                              const std::string &rvar_loop,
                              bool is_raw_wrapper,
                              bool direct_rvar_edge,
                              uint64_t stack_budget,
                              uint64_t tier_budget,
                              double prio,
                              std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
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
    const std::vector<int64_t> pbox = compute_exact_producer_box_extents(
        ctx.dag, pnode, cnode, c_box, &lfp->rvar_slices);
    const uint64_t slice_bytes = compute_box_bytes(pnode, pbox);
    if (slice_bytes == 0 || slice_bytes > tier_budget) {
        return false;
    }
    if (!direct_rvar_edge) {
        const uint64_t full_bytes = compute_box_bytes(
            pnode, compute_exact_producer_box_extents(ctx.dag, pnode, cnode, c_box));
        if (slice_bytes >= full_bytes) {
            return false;
        }
    }

    const MemoryType mem = is_gpu ?
                               MemoryType::GPUShared :
                               (slice_bytes <= stack_budget ? MemoryType::Stack : MemoryType::Auto);
    ScheduleTree cand = base_tree;
    if (is_raw_wrapper) {
        if (!is_gpu && slice_bytes > stack_budget) {
            return false;
        }
        StagingSpec wrap = build_edge_staging_spec(
            ctx, pnode, pspec.placement, cnode, cspec, {cnode.name}, rvar_loop,
            pbox, slice_bytes, mem);
        const bool is_async = (wrap.memory_type == MemoryType::GPUSharedAsync);
        if (wrap_stage_edge(cand, ctx.dag, pnode.topo_index, std::move(wrap))) {
            emit_move(out, "StageOperand:RVarSlice", pnode.name, std::move(cand),
                      cnode.subgraph_id, {pnode.name, cnode.name}, prio,
                      "staged " + format_bytes(static_cast<double>(slice_bytes)) +
                          " RVar input panel in " +
                          (is_async ? std::string("GPUSharedAsync") :
                           is_gpu   ? std::string("GPUShared") :
                                      std::string("Stack")) +
                          " at " + cnode.name + "." + rvar_loop,
                      ScheduleLock::Placement | ScheduleLock::Storage);
            return true;
        }
        return false;
    }

    if (!attach_compute_at(cand, ctx.dag, pnode.topo_index, cnode.name, rvar_loop,
                           mem, /*hoist_storage=*/false)) {
        return false;
    }
    FuncScheduleSpec *fs = cand.find_func(pnode.name);
    if (fs != nullptr) {
        fs->bound_extents.clear();
        if (direct_rvar_edge) {
            const std::vector<std::string> p_args = get_pure_storage_args(pnode);
            for (size_t d = 0; d < p_args.size() && d < pbox.size() && d < pnode.root_bounds.size(); ++d) {
                if (pbox[d] >= 1 && pbox[d] < pnode.root_bounds[d].extent_est &&
                    pbox[d] <= ctx.tuning.tactics.rvar_slice_max_bound_extent) {
                    fs->bound_extents.push_back(BoundExtentSpec{p_args[d], static_cast<int>(pbox[d])});
                }
            }
        }
        if (is_gpu) {
            retile_attached_gpu_shared(*fs, pnode, ctx, pbox, &cspec);
        } else {
            retile_attached(*fs, pnode, ctx, DominanceLatticeLevel::OuterTileComputeAt, &pbox);
        }
    }
    emit_move(out, "StageOperand:RVarSlice", pnode.name, cand,
              cnode.subgraph_id, {pnode.name, cnode.name}, prio,
              "fused RVar-bound producer (" + format_bytes(static_cast<double>(slice_bytes)) +
                  " slice) at " + cnode.name + "." + rvar_loop + " in " +
                  (is_gpu ? std::string("GPUShared") : std::string("Stack")),
              ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);

    // Coupled RVar Cone Fusion: recursively pull private single-consumer upstream producers
    // of `pnode` (e.g. `input_bounded -> depthwise_convolved`, or `d -> blur_d_y -> blur_d` in
    // `nl_means`) into `(cnode, rvar_loop)` when the live slice fits `tier_budget`.
    ScheduleTree cone_cand = cand;
    uint64_t cone_bytes = slice_bytes;
    std::set<std::string> cone_mutated = {pnode.name, cnode.name};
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
            const FuncScheduleSpec *up_spec = cone_cand.find_func(up_name);
            if (!up_spec || up_spec->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            const std::vector<int64_t> up_box =
                compute_exact_producer_box_extents(ctx.dag, *up_n, cur_n, cur.box);
            if (is_zero_alu_alias(ctx.dag, *up_n) && can_inline_func(*up_n)) {
                if (up_spec->placement != PlacementKind::ComputeInline) {
                    if (inline_func(cone_cand, ctx.dag, up_n->topo_index)) {
                        cone_mutated.insert(up_name);
                        added_upstream = true;
                    }
                }
                worklist.push_back({up_n->topo_index, up_box, cur.materialized_bytes});
                continue;
            }
            if (up_spec->placement == PlacementKind::ComputeInline) {
                const int64_t up_area =
                    max_outgoing_stencil_span(ctx.dag, *up_n, 0) *
                    max_outgoing_stencil_span(ctx.dag, *up_n, 1) *
                    max_outgoing_stencil_span(ctx.dag, *up_n, 2);
                const bool stage_inlined_boundary =
                    !is_gpu &&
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
                (is_gpu ? (cur.materialized_bytes + up_bytes <= tier_budget) :
                          (cone_bytes + up_bytes <= tier_budget));
            if (!fits_tier) {
                continue;
            }
            const MemoryType up_mem =
                is_gpu ? MemoryType::GPUShared :
                         (up_bytes <= stack_budget ? MemoryType::Stack : MemoryType::Auto);
            if (attach_compute_at(cone_cand, ctx.dag, up_n->topo_index, cnode.name, rvar_loop,
                                  up_mem, /*hoist_storage=*/false)) {
                if (FuncScheduleSpec *ufs = cone_cand.find_func(up_name)) {
                    if (is_gpu) {
                        retile_attached_gpu_shared(*ufs, *up_n, ctx, up_box, &cspec);
                    } else {
                        retile_attached(*ufs, *up_n, ctx, DominanceLatticeLevel::OuterTileComputeAt, &up_box);
                    }
                }
                cone_bytes = is_gpu ? (std::max)(cone_bytes, cur.materialized_bytes + up_bytes) :
                                      (cone_bytes + up_bytes);
                cone_mutated.insert(up_name);
                added_upstream = true;
                ++materialized_upstream_count;
                if (is_gpu && materialized_upstream_count == 1) {
                    emit_move(out, "StageOperand:CoupledRVarCone", pnode.name, cone_cand,
                              cnode.subgraph_id, cone_mutated, prio,
                              "fused immediate coupled RVar producer (" +
                                  format_bytes(static_cast<double>(cone_bytes)) + " slice) at " +
                                  cnode.name + "." + rvar_loop + " in GPUShared",
                              ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
                }
                worklist.push_back({up_n->topo_index, up_box, up_bytes});
            }
        }
    }
    if (added_upstream) {
        emit_move(out, "StageOperand:CoupledRVarCone", pnode.name, std::move(cone_cand),
                  cnode.subgraph_id, std::move(cone_mutated), prio,
                  "fused coupled RVar producer cone (" +
                      format_bytes(static_cast<double>(cone_bytes)) + " total slice) at " +
                      cnode.name + "." + rvar_loop + " in " +
                      (is_gpu ? std::string("GPUShared") : std::string("Stack")),
                  ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
    }
    return true;
}

void propose_rvar_slice_staging(const TacticalContext &ctx,
                                const ScheduleTree &base_tree,
                                std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    const uint64_t l2_budget = tier_budget_bytes(ctx, MemoryTierId::L2);
    const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    const uint64_t tier_budget = is_gpu ? shared_budget : l2_budget;
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    int emitted = 0;
    for (const FuncNode &pnode : ctx.dag.nodes) {
        if (emitted >= ctx.tuning.tactics.rvar_slice_max_producers) {
            break;
        }
        if (pnode.is_output || is_extern_func(pnode) || pnode.consumers.empty()) {
            continue;
        }
        const FuncScheduleSpec *pspec = base_tree.find_func(pnode.name);
        if (!pspec || pspec->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        const bool is_raw_wrapper = pnode.is_wrapper && pnode.producers.empty();
        if (!is_raw_wrapper && pspec->placement == PlacementKind::ComputeInline) {
            continue;
        }
        if (is_raw_wrapper && has_staging(*pspec, StagingKind::WrapEdge)) {
            continue;
        }

        const auto read_sites = collect_effective_read_sites(ctx.dag, base_tree, pnode.topo_index);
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
            continue;
        }
        const FuncNode *cnode = &ctx.dag.nodes[static_cast<size_t>(target_cidx)];
        const FuncScheduleSpec *cspec = base_tree.find_func(cnode->name);
        if (!cspec || cspec->placement == PlacementKind::ComputeInline) {
            continue;
        }

        bool direct_rvar_edge = false;
        for (const EdgeFootprint &ef : cnode->incoming_edges) {
            if (ef.producer_name == pnode.name && ef.consumer_stage >= 1 &&
                ef.binds_rvar_to_pure_dim) {
                target_stage = ef.consumer_stage;
                direct_rvar_edge = true;
                break;
            }
        }
        if (target_stage < 1) {
            continue;
        }
        if (!direct_rvar_edge) {
            const StageAnalysis *csa = find_stage_analysis(*cnode, target_stage);
            if (!csa || csa->rvars.empty()) {
                continue;
            }
        }
        const StageScheduleSpec *cst = find_stage_spec(*cspec, target_stage);
        if (cst == nullptr) {
            continue;
        }
        const SimulatedStage sim = simulate_stage_loops(*cnode, ctx.trace, *cst);
        if (!sim.valid) {
            continue;
        }

        // Try both outermost and innermost distinct serial `RVar` loops: attaching at an inner
        // `RVar` (e.g. `s_dom.x` inside `s_dom.y` on 2D patch reductions like `nl_means`) slices
        // both `(dx, dy)` to extent 1 so the entire multi-stage upstream cone fits in `GPUShared`.
        std::vector<std::string> candidate_rvars;
        for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
            const SimulatedLoop &sl = sim.inner_to_outer[static_cast<size_t>(k)];
            if (sl.is_rvar && sl.annotation == LoopAnnotation::Serial) {
                candidate_rvars.push_back(sl.var);
                break;
            }
        }
        if (is_gpu) {
            for (size_t k = 0; k < sim.inner_to_outer.size(); ++k) {
                const SimulatedLoop &sl = sim.inner_to_outer[k];
                if (sl.is_rvar && sl.annotation == LoopAnnotation::Serial) {
                    if (candidate_rvars.empty() || candidate_rvars.front() != sl.var) {
                        candidate_rvars.push_back(sl.var);
                    }
                    break;
                }
            }
        }
        bool any_emitted = false;
        for (const std::string &rvar_loop : candidate_rvars) {
            if (emit_rvar_slice_for_loop(ctx, base_tree, pnode, *pspec, *cnode, *cspec, *cst,
                                         rvar_loop, is_raw_wrapper, direct_rvar_edge,
                                         stack_budget, tier_budget, prio, out)) {
                any_emitted = true;
            }
        }
        if (any_emitted) {
            ++emitted;
        }
    }
}

void propose_external_gather_staging(const TacticalContext &ctx,
                                     const ScheduleTree &base_tree,
                                     std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    const uint64_t cap = is_gpu ?
                             (shared_budget / 2) :
                             (std::min)(stack_budget, tier_budget_bytes(ctx, MemoryTierId::L1D));
    const double prio = ctx.tuning.tactics.local_rewrite_priority;

    int emitted = 0;
    for (const FuncNode &pnode : ctx.dag.nodes) {
        if (emitted >= ctx.tuning.tactics.external_gather_max_producers) {
            break;
        }
        if (pnode.is_output || is_extern_func(pnode) || pnode.consumers.empty()) {
            continue;
        }
        const FuncScheduleSpec *pspec = base_tree.find_func(pnode.name);
        if (!pspec || pspec->placement != PlacementKind::ComputeRoot ||
            pspec->has_lock(ScheduleLock::Placement) || has_staging(*pspec, StagingKind::WrapEdge)) {
            continue;
        }

        for (const std::string &cname : pnode.consumers) {
            const FuncNode *cnode = ctx.dag.find_node(cname);
            const FuncScheduleSpec *cspec = cnode ? base_tree.find_func(cname) : nullptr;
            if (!cnode || !cspec || cspec->placement != PlacementKind::ComputeRoot ||
                cspec->stages.empty()) {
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
            if (!sim.valid || sim.inner_to_outer.empty()) {
                continue;
            }
            std::string anchor_var;
            if (is_gpu) {
                for (const SimulatedLoop &sl : sim.inner_to_outer) {
                    if (sl.annotation == LoopAnnotation::GPUBlock) {
                        anchor_var = sl.var;
                        break;
                    }
                }
            } else {
                for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                    if (sim.inner_to_outer[static_cast<size_t>(k)].annotation == LoopAnnotation::Parallel) {
                        anchor_var = sim.inner_to_outer[static_cast<size_t>(k)].var;
                        break;
                    }
                }
            }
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
            if (box_bytes == 0 || box_bytes > cap) {
                continue;
            }

            StagingSpec wrap = build_edge_staging_spec(
                ctx, pnode, pspec->placement, *cnode, *cspec, {cnode->name}, anchor_var,
                pbox, box_bytes, is_gpu ? MemoryType::GPUShared : MemoryType::Stack,
                /*adapt_gpu_threads=*/false);

            ScheduleTree cand = base_tree;
            if (wrap_stage_edge(cand, ctx.dag, pnode.topo_index, std::move(wrap))) {
                emit_move(out, "StageOperand:ExternalGather", pnode.name, std::move(cand),
                          cnode->subgraph_id, {pnode.name, cnode->name}, prio,
                          "staged coarse/gathered " + format_bytes(static_cast<double>(box_bytes)) +
                              " external brick in " +
                              (is_gpu ? std::string("GPUShared") : std::string("Stack")) +
                              " via .in(" + cnode->name + ") at " + cnode->name + "." + anchor_var,
                          ScheduleLock::Placement | ScheduleLock::Storage);
                ++emitted;
                break;
            }
        }
    }
}

void propose_async_shared_copy(const TacticalContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<ScheduleMove> &out) {
    if (!ctx.hw_model.caps.is_gpu || !ctx.tuning.grammar.enable_gpu_shared_async ||
        ctx.hw_model.caps.async_copy_units.empty()) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    GPUCandidateConfig async_gcfg;
    async_gcfg.use_async_shared_copy = true;

    std::map<std::pair<std::string, std::string>, std::vector<std::pair<int, size_t>>> by_anchor;
    for (const FuncNode &node : ctx.dag.nodes) {
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->stagings.empty() || orig->has_lock(ScheduleLock::Storage)) {
            continue;
        }
        for (size_t si = 0; si < orig->stagings.size(); ++si) {
            const StagingSpec &vn = orig->stagings[si];
            const FuncNode *anchor = ctx.dag.find_node(vn.effective_anchor_func());
            if (!anchor || !wrap_edge_supports_async_copy(node, anchor, vn, ctx.hw_model.caps)) {
                continue;
            }
            by_anchor[{anchor->name, vn.compute_at_var}].emplace_back(node.topo_index, si);
        }
    }
    for (const auto &[key, items] : by_anchor) {
        const FuncNode *anchor = ctx.dag.find_node(key.first);
        if (!anchor || items.empty()) {
            continue;
        }
        ScheduleTree cand = base_tree;
        std::set<std::string> mutated;
        for (const auto &[idx, si] : items) {
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(idx)];
            FuncScheduleSpec *fs = cand.find_func(node.name);
            if (fs == nullptr || si >= fs->stagings.size()) {
                continue;
            }
            std::vector<int64_t> box_est;
            for (const DimBound &db : node.root_bounds) {
                box_est.push_back(db.extent_est);
            }
            try_upgrade_to_gpu_shared_async(
                node, *anchor, fs->placement, box_est, ctx.target, async_gcfg,
                ctx.tuning.grammar, fs->stagings[si]);
            if (fs->stagings[si].memory_type == MemoryType::GPUSharedAsync) {
                mutated.insert(node.name);
            }
        }
        if (!mutated.empty()) {
            emit_move(out, "StageOperand:AsyncSharedCopy", anchor->name, std::move(cand),
                      anchor->subgraph_id, std::move(mutated), prio,
                      "upgraded GPUShared .in() panel(s) at " + key.first + "." + key.second +
                          " to GPUSharedAsync (cp.async)",
                      ScheduleLock::Storage);
        }
    }
}

void propose_double_stage_register(const TacticalContext &ctx,
                                   const ScheduleTree &base_tree,
                                   std::vector<ScheduleMove> &out) {
    if (!ctx.hw_model.caps.is_gpu) {
        return;
    }
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    for (const FuncNode &node : ctx.dag.nodes) {
        const FuncScheduleSpec *orig = base_tree.find_func(node.name);
        if (!orig || orig->has_lock(ScheduleLock::Storage)) {
            continue;
        }
        // Path A: attach second-level register staging onto an existing `GPUShared` `WrapEdge`.
        for (size_t si = 0; si < orig->stagings.size(); ++si) {
            const StagingSpec &vn = orig->stagings[si];
            if (vn.kind != StagingKind::WrapEdge || vn.stage_loads_in_registers ||
                vn.consumer_funcs.size() != 1 ||
                (vn.memory_type != MemoryType::GPUShared &&
                 vn.memory_type != MemoryType::GPUSharedAsync)) {
                continue;
            }
            const FuncNode *cnode = ctx.dag.find_node(vn.consumer_funcs[0]);
            const FuncScheduleSpec *cspec = cnode ? base_tree.find_func(cnode->name) : nullptr;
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

            ScheduleTree cand = base_tree;
            FuncScheduleSpec *fs = cand.find_func(node.name);
            if (fs == nullptr || si >= fs->stagings.size()) {
                continue;
            }
            fs->stagings[si] = std::move(upgraded);
            emit_move(out, "StageOperand:DoubleStageRegister", node.name, std::move(cand),
                      cnode->subgraph_id, {node.name, cnode->name}, prio,
                      "added register double-staging (.in().in()) at " + cnode->name + "." +
                          fs->stagings[si].reg_compute_at_var +
                          " to keep shared-memory panel operands in registers",
                      ScheduleLock::Storage);
        }

        // Path B: attach per-thread `MemoryType::Register` load staging (`.in()`) onto a
        // `ComputeAt(..., GPUShared)` producer.
        if (orig->placement == PlacementKind::ComputeAt &&
            orig->memory_type == MemoryType::GPUShared &&
            orig->stagings.empty() && !orig->compute_at_func.empty() &&
            !orig->compute_at_var.empty()) {
            const FuncNode *hnode = ctx.dag.find_node(orig->compute_at_func);
            const FuncScheduleSpec *hspec = hnode ? base_tree.find_func(hnode->name) : nullptr;
            if (!hnode || !hspec || hspec->stages.empty() || hspec->unroll_factor < 4) {
                continue;
            }
            const auto hfp = compute_loop_footprint(
                *hnode, ctx.trace, hspec->stages[0], orig->compute_at_var);
            if (!hfp.has_value()) {
                continue;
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
            reg_in.compute_at_var = orig->compute_at_var;
            reg_in.memory_type = MemoryType::Register;
            reg_in.bx = eff_bx;
            reg_in.by = eff_by;
            try_attach_register_load_stage_in(
                ctx.dag, node, *hnode, *hspec, hfp->pure_box, gcfg, ctx.tuning.grammar, reg_in);
            if (!reg_in.stage_loads_in_registers) {
                continue;
            }
            const std::string reg_at_var = reg_in.compute_at_var;
            ScheduleTree cand = base_tree;
            if (wrap_stage_edge(cand, ctx.dag, node.topo_index, std::move(reg_in))) {
                emit_move(out, "StageOperand:DoubleStageRegister", node.name, std::move(cand),
                          hnode->subgraph_id, {node.name, hnode->name}, prio,
                          "added per-thread register load staging (.in()) on GPUShared tile at " +
                              hnode->name + "." + reg_at_var,
                          ScheduleLock::Storage);
            }
        }
    }
}

// Unified memory-hierarchy operand staging and tier-promotion tactic covering `MemoryTierPromotion`,
// `EdgeOperandStaging`, `RVarSliceStaging`, `ExternalGatherStaging`, `AsyncSharedCopy`, and
// `DoubleStageRegister`.
class StageOperandTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "StageOperand";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GroupMerge |
               TacticTrigger::MemoryBound | TacticTrigger::ComputeBound |
               TacticTrigger::GatherScatter;
    }

    std::string explain_applied(const ExplainContext &ctx, int func_idx) const override {
        if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        for (const StagingSpec &vn : spec.stagings) {
            if (vn.kind == StagingKind::WrapEdge && vn.memory_type == MemoryType::GPUSharedAsync) {
                return "Uses hardware asynchronous global-to-shared copies (cp.async) to overlap operand staging with compute.";
            }
        }
        return {};
    }

    std::string diagnose_missed(const ExplainContext &ctx, int func_idx) const override {
        if (!ctx.hw_model.caps.is_gpu || func_idx < 0 ||
            static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (!ctx.hw_model.caps.async_copy_units.empty()) {
            for (const StagingSpec &vn : spec.stagings) {
                const FuncNode *anchor = ctx.dag.find_node(vn.effective_anchor_func());
                if (wrap_edge_supports_async_copy(node, anchor, vn, ctx.hw_model.caps)) {
                    return "shared-memory .in() panel qualifies for hardware cp.async (GPUSharedAsync) to hide global load latency.";
                }
            }
        }
        if (!node.is_output && !is_extern_func(node) &&
            spec.placement == PlacementKind::ComputeAt &&
            spec.memory_type == MemoryType::Auto && spec.est_l1_bytes > 0) {
            const uint64_t sh_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
            const bool has_stencil_reuse =
                max_outgoing_stencil_span(ctx.dag, node, 0) > 1 ||
                max_outgoing_stencil_span(ctx.dag, node, 1) > 1 ||
                node.consumers.size() >= 2;
            if (has_stencil_reuse && spec.est_l1_bytes <= sh_budget / 2) {
                return "nested GPU producer (" + format_bytes(static_cast<double>(spec.est_l1_bytes)) +
                       ") fits comfortably in GPU shared memory but uses default memory.";
            }
        }
        return {};
    }

struct StencilChainEdge {
    int prod_idx = -1;
    int cons_idx = -1;
    int64_t halo_x = 0;
    int64_t halo_y = 0;
};

static std::vector<StencilChainEdge> collect_gpu_stencil_chain_edges(
    const TacticalContext &ctx,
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
            if (!cand_p) continue;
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

static void emit_gpu_chain_staging_for_shape(const TacticalContext &ctx,
                                             const ScheduleTree &base_tree,
                                             const Subgraph &sg,
                                             const std::vector<StencilChainEdge> &chain_edges,
                                             int load_bx,
                                             int load_by,
                                             int coarsen,
                                             uint64_t cap,
                                             size_t min_edges,
                                             double prio,
                                             bool shrink_halo_x,
                                             std::vector<ScheduleMove> &out) {
    // Shrink consumer output threads by the stencil halo when it lands on exact warp-aligned
    // shared tile dimensions (`eff_bx * coarsen + halo_x == load_bx * coarsen`), eliminating
    // remainder `GuardWithIf` iterations in the cooperative shared-memory loader.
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

    ScheduleTree sh_cand = base_tree;
    ScheduleTree reg_cand = base_tree;
    std::set<std::string> mutated;
    size_t sh_count = 0;
    size_t reg_count = 0;

    GPUCandidateConfig gcfg;
    gcfg.bx = eff_bx;
    gcfg.by = eff_by;
    gcfg.coarsen_x = coarsen;
    gcfg.coarsen_y = coarsen;
    gcfg.stage_rvar_in_shared = true;
    gcfg.allow_round_up_outer = (ctx.dag.subgraphs.size() == 1);
    gcfg.lattice_level = DominanceLatticeLevel::AllRoot;

    // Also coarsen the chain's entry producer stage (e.g. `stage_1` reading `repeat_edge`) when
    // unlocked so it matches the chain's warp-aligned CTA shape.
    if (!chain_edges.empty()) {
        const FuncNode &entry_node = ctx.dag.nodes[static_cast<size_t>(chain_edges.front().prod_idx)];
        FuncScheduleSpec *es_sh = sh_cand.find_func(entry_node.name);
        FuncScheduleSpec *es_reg = reg_cand.find_func(entry_node.name);
        if (es_sh && es_reg && !es_sh->has_lock(ScheduleLock::Stages)) {
            apply_stage_schedules(*es_sh, entry_node, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                  CPUCandidateConfig{}, gcfg, ctx.tuning.grammar);
            es_sh->never_partition_all = true;
            *es_reg = *es_sh;
        }
    }

    auto clear_wrap_edges = [](FuncScheduleSpec *ps) {
        if (!ps) return;
        ps->stagings.erase(
            std::remove_if(ps->stagings.begin(), ps->stagings.end(),
                           [](const StagingSpec &s) { return s.kind == StagingKind::WrapEdge; }),
            ps->stagings.end());
    };

    for (const StencilChainEdge &edge : chain_edges) {
        const FuncNode &pnode = ctx.dag.nodes[static_cast<size_t>(edge.prod_idx)];
        const FuncNode &cnode = ctx.dag.nodes[static_cast<size_t>(edge.cons_idx)];
        FuncScheduleSpec *cs_sh = sh_cand.find_func(cnode.name);
        FuncScheduleSpec *cs_reg = reg_cand.find_func(cnode.name);
        if (!cs_sh || !cs_reg) {
            continue;
        }
        clear_wrap_edges(sh_cand.find_func(pnode.name));
        clear_wrap_edges(reg_cand.find_func(pnode.name));
        apply_stage_schedules(*cs_sh, cnode, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                              CPUCandidateConfig{}, gcfg, ctx.tuning.grammar);
        cs_sh->never_partition_all = true;
        *cs_reg = *cs_sh;

        if (cs_sh->stages.empty()) {
            continue;
        }
        std::string outer_var;
        const SimulatedStage sim = simulate_stage_loops(cnode, ctx.trace, cs_sh->stages[0]);
        if (!sim.valid) {
            continue;
        }
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (sl.annotation == LoopAnnotation::GPUBlock) {
                outer_var = sl.var;
                break;
            }
        }
        if (outer_var.empty()) {
            continue;
        }
        const auto loop_fp = compute_loop_footprint(cnode, ctx.trace, cs_sh->stages[0], outer_var);
        if (!loop_fp.has_value()) {
            continue;
        }
        const std::vector<int64_t> pbox =
            compute_exact_producer_box_extents(ctx.dag, pnode, cnode, loop_fp->pure_box);
        const uint64_t box_bytes = compute_box_bytes(pnode, pbox);
        if (box_bytes == 0 || box_bytes > cap) {
            continue;
        }
        StagingSpec wrap = build_edge_staging_spec(
            ctx, pnode, PlacementKind::ComputeRoot, cnode, *cs_sh, {cnode.name}, outer_var,
            pbox, box_bytes, MemoryType::GPUShared, /*adapt_gpu_threads=*/true,
            /*override_gpu_bx=*/load_bx, /*override_gpu_by=*/load_by);
        // Preserve power-of-two / warp-aligned shared row strides for horizontal 2D stencil reads
        // so row indexing stays a shift without padding shared memory.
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
            ctx.dag, pnode, cnode, *cs_reg, loop_fp->pure_box, gcfg, ctx.tuning.grammar, wrap_reg);

        if (wrap_stage_edge(sh_cand, ctx.dag, edge.prod_idx, std::move(wrap))) {
            mutated.insert(pnode.name);
            mutated.insert(cnode.name);
            ++sh_count;
        }
        if (wrap_reg.stage_loads_in_registers &&
            wrap_stage_edge(reg_cand, ctx.dag, edge.prod_idx, std::move(wrap_reg))) {
            ++reg_count;
        }
    }

    const std::string &sink_name =
        ctx.dag.nodes[static_cast<size_t>(chain_edges.back().cons_idx)].name;
    if (sh_count >= min_edges) {
        emit_move(out, "StageOperand:ChainSharedStaging", sink_name,
                  std::move(sh_cand), sg.id, mutated, prio,
                  "staged " + std::to_string(sh_count) + " stencil chain edges in GPUShared with " +
                      std::to_string(eff_bx) + "x" + std::to_string(eff_by) + " blocks (" +
                      std::to_string(coarsen) + "x" + std::to_string(coarsen) + " coarsened, " +
                      std::to_string(load_bx) + "x" + std::to_string(load_by) + " load threads)",
                  ScheduleLock::Storage | ScheduleLock::Stages);
    }
    if (reg_count >= min_edges) {
        emit_move(out, "StageOperand:ChainDoubleStageRegister", sink_name,
                  std::move(reg_cand), sg.id, std::move(mutated), prio,
                  "double-staged " + std::to_string(reg_count) +
                      " stencil chain edges via GPUShared->Register (.in().in()) with " +
                      std::to_string(eff_bx) + "x" + std::to_string(eff_by) + " blocks (" +
                      std::to_string(coarsen) + "x" + std::to_string(coarsen) + " coarsened)",
                  ScheduleLock::Storage | ScheduleLock::Stages);
    }
}

// Uniformly stages every root-to-root stencil edge in a deep 2D GPU stencil chain (e.g. 32-stage
// 5x5 stencil chains) into `GPUShared` (`.in()`) and optionally double-stages loads into `Register`
// (`.in().in()`) with thread coarsening and halo-aligned shared tiles.
static void propose_gpu_chain_shared_staging(const TacticalContext &ctx,
                                             const ScheduleTree &base_tree,
                                             std::vector<ScheduleMove> &out) {
    if (!ctx.hw_model.caps.is_gpu) {
        return;
    }
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    const uint64_t hw_shared =
        ctx.hw_model.raw_profile.gpu.threadgroup_memory_bytes > 0 ?
            ctx.hw_model.raw_profile.gpu.threadgroup_memory_bytes :
            shared_budget;
    const uint64_t cap = (std::min)(hw_shared, shared_budget);
    const double prio = ttune.local_rewrite_priority;
    const int max_wg = (std::max)(ttune.min_gpu_threads_per_block, ctx.hw_model.caps.max_gpu_workgroup_threads);
    const size_t min_edges = static_cast<size_t>((std::max)(2, ttune.chain_staging_min_edges));
    const int64_t min_stencil_area = static_cast<int64_t>((std::max)(2, ttune.chain_staging_min_stencil_area));
    const int coarsen = (std::max)(1, ttune.chain_staging_coarsen_factor);

    const int warp = (std::max)(1, ctx.hw_model.caps.warp_width);
    const int half_warp = (std::max)(4, warp / 2);
    // Prefer a full-warp X cooperative loader (`warp x by`) so every shared-memory load row
    // coalesces across a complete warp/SIMD-group; fall back to a square CTA if that exceeds `max_wg`.
    std::vector<std::pair<int, int>> block_shapes;
    if (warp * ttune.shared_merge_block_y <= max_wg) {
        block_shapes.emplace_back(warp, ttune.shared_merge_block_y);
    } else {
        block_shapes.emplace_back(half_warp, half_warp);
    }
    for (const Subgraph &sg : ctx.dag.subgraphs) {
        if (ctx.target_subgraph_id >= 0 && sg.id != ctx.target_subgraph_id) {
            continue;
        }
        if (sg.func_indices.size() <= min_edges) {
            continue;
        }
        // Only apply uniform root-to-root chain double-staging on clean AllRoot chains without
        // partially fused GPUShared stages (which would leave edges unstaged and evict the full chain).
        bool has_partial_shared = false;
        for (int fi : sg.func_indices) {
            if (fi >= 0 && static_cast<size_t>(fi) < base_tree.funcs.size() &&
                base_tree.funcs[static_cast<size_t>(fi)].memory_type == MemoryType::GPUShared) {
                has_partial_shared = true;
                break;
            }
        }
        if (has_partial_shared) {
            continue;
        }
        const std::vector<StencilChainEdge> chain_edges =
            collect_gpu_stencil_chain_edges(ctx, base_tree, sg, min_stencil_area);
        if (chain_edges.size() < min_edges) {
            continue;
        }
        for (const auto &[load_bx, load_by] : block_shapes) {
            if (load_bx <= 0 || load_by <= 0 || load_bx * load_by > max_wg) {
                continue;
            }
            emit_gpu_chain_staging_for_shape(
                ctx, base_tree, sg, chain_edges, load_bx, load_by, coarsen, cap, min_edges, prio,
                /*shrink_halo_x=*/true, out);
            // When halo-shrunk X threads break full-warp alignment (e.g. 30x6 = 180 threads),
            // also emit the warp-aligned `(load_bx, eff_by)` sibling so CUDA can choose coalesced
            // 32-wide warp stores without disturbing Metal's exact power-of-two shared tile.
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
                    ctx, base_tree, sg, chain_edges, load_bx, load_by, coarsen, cap, min_edges, prio,
                    /*shrink_halo_x=*/false, out);
            }
        }
    }
}

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        propose_memory_tier_promotion(ctx, base_tree, out);
        propose_edge_operand_staging(ctx, base_tree, out);
        propose_gpu_chain_shared_staging(ctx, base_tree, out);
        propose_rvar_slice_staging(ctx, base_tree, out);
        propose_external_gather_staging(ctx, base_tree, out);
        propose_async_shared_copy(ctx, base_tree, out);
        propose_double_stage_register(ctx, base_tree, out);
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_stage_operand_tactic() {
    return std::make_unique<StageOperandTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
