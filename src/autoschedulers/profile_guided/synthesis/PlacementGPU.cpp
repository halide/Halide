#include "synthesis/Storage.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "schedule/State.h"
#include "synthesis/CandidateConfig.h"
#include "synthesis/TensorTiler.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Largest compile-time-constant trailing channel extent a thread may read whole.
constexpr int64_t kMaxThreadPrivateChannelExtent = 8;

// True when every outgoing edge of `node` is pointwise along spatial GPU block/thread axes
// (`d < 2`) and any wider span on trailing dims (`d >= 2`, e.g. reading channels `c` and `3`) is a
// small compile-time-constant channel axis (`<= 8`) not bound to threads.
bool outgoing_edges_spatially_thread_private(const FuncGraphInfo &dag, const FuncNode &node) {
    if (all_outgoing_edges_pointwise(dag, node)) {
        return true;
    }
    if (node.root_bounds.size() < 3) {
        return false;
    }
    return !any_outgoing_edge(dag, node, [&](const FuncNode &, const EdgeFootprint &ef) {
        if (ef.has_data_dependent_gather || ef.is_downsample || ef.is_upsample ||
            ef.binds_rvar_to_pure_dim) {
            return true;
        }
        for (size_t d = 0; d < ef.stencil_span_per_dim.size(); ++d) {
            if (ef.stencil_span_per_dim[d] <= 1) {
                continue;
            }
            if (d < 2 || d >= node.root_bounds.size() ||
                !node.root_bounds[d].is_constant || node.root_bounds[d].extent_est > kMaxThreadPrivateChannelExtent) {
                return true;
            }
        }
        return false;
    });
}

// 1. Update-stage `RVar` / `ro` cooperative `GPUShared` slice/panel fusion (Invariant 2 + 7 + 8).
//    On GPU, `GPUShared` barriers inside an `RVar` loop require the `RVar`'s owning `Func` to be
//    either `ComputeRoot` or a block-level `MemoryType::Register` accumulator (never nested inside
//    another `GPUShared` stage's `RVar` loop).
bool try_place_gpu_rvar_panel(PlacementState &state,
                              ScheduleTree &tree,
                              const PlacementContext &ctx,
                              const PlacementContext &eff_ctx,
                              const LatticeSite &site,
                              int innermost_block_pos) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const GPUCandidateConfig &eff_gpu_cfg = eff_ctx.gpu_cfg;
    const bool is_raw_in_wrap = (node.is_wrapper && node.producers.empty() && eff_gpu_cfg.stage_rvar_in_shared);
    RVarFusionCandidate rvar_cand = find_rvar_fusion_candidate(
        state, ctx.dag, node, site.read_sites, site.lcp, innermost_block_pos,
        site.outer_box_bytes, is_raw_in_wrap, ctx.gtune);
    bool rvar_host_ok = false;
    int rvar_owner_idx = site.common_root_host;
    if (rvar_cand.valid) {
        if (const FuncNode *rv_owner = ctx.dag.find_node(site.lcp[rvar_cand.lcp_pos].func_name)) {
            rvar_owner_idx = rv_owner->topo_index;
            const FuncScheduleSpec &rv_spec = tree.funcs[rv_owner->topo_index];
            rvar_host_ok = (rv_spec.placement == PlacementKind::ComputeRoot ||
                            rv_spec.memory_type == MemoryType::Register);
        }
    }
    const int rvar_birth = is_raw_in_wrap ? rvar_owner_idx : site.idx;
    if (rvar_cand.valid && rvar_host_ok &&
        state.can_fit_gpu_shared(site.common_root_host, rvar_birth, rvar_owner_idx, rvar_cand.box_bytes)) {
        if (is_raw_in_wrap && site.read_sites.size() == 1) {
            // Stage raw `Input<Buffer>` panel via `f.in(consumer)` ONLY when distinct threads
            // in the CTA actually share elements of the panel (`N_threads * B_1thread >= 2 * B_CTA`);
            // thread-disjoint panels (e.g. a per-channel filter on a 1-warp channel-lane CTA) have no
            // cross-thread reuse and are better served from L1/constant cache than from `GPUShared`.
            const FuncNode &cnode = ctx.dag.nodes[site.read_sites[0].first];
            const FuncNode *anchor_node = ctx.dag.find_node(site.lcp[rvar_cand.lcp_pos].func_name);
            bool has_cross_thread_sharing = true;
            if (anchor_node != nullptr && eff_gpu_cfg.by <= 1 && rvar_cand.box_bytes >= 8192) {
                std::vector<int64_t> c_tbox;
                std::vector<bool> c_tconst;
                compute_gpu_per_thread_consumer_box(
                    cnode, tree.funcs[cnode.topo_index], state.outer_box_of[cnode.topo_index],
                    eff_gpu_cfg, c_tbox, c_tconst);
                std::map<std::string, int64_t> fixed_rv;
                for (int k = 0; k <= rvar_cand.lcp_pos; ++k) {
                    if (site.lcp[k].func_name == cnode.name && site.lcp[k].is_rvar && !site.lcp[k].origin_rvar.empty()) {
                        fixed_rv[site.lcp[k].origin_rvar] = site.lcp[k].step_extent;
                    }
                }
                const std::vector<int64_t> pb_1t = compute_exact_producer_box_extents(
                    ctx.dag, node, cnode, c_tbox, fixed_rv.empty() ? nullptr : &fixed_rv);
                const uint64_t bytes_1t = compute_box_bytes(node, pb_1t);
                const uint64_t n_thr =
                    static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.bx)) *
                    static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.by));
                has_cross_thread_sharing = (n_thr * bytes_1t >= 2ULL * rvar_cand.box_bytes);
            }
            if (anchor_node != nullptr && has_cross_thread_sharing) {
                spec.placement = PlacementKind::ComputeInline;
                StagingSpec vn;
                vn.kind = StagingKind::WrapEdge;
                vn.consumer_funcs.push_back(cnode.name);
                vn.anchor_func = anchor_node->name;
                vn.compute_at_var = site.lcp[rvar_cand.lcp_pos].var_name;
                vn.memory_type = MemoryType::GPUShared;
                const int64_t p_e0 = !rvar_cand.box_extents.empty() ? rvar_cand.box_extents[0] : 1;
                adapt_gpu_shared_in_threads(
                    node, ctx.target, ctx.hw, p_e0, eff_gpu_cfg.bx, eff_gpu_cfg.by,
                    vn.bx, vn.by, vn.vec_lanes);
                vn.align_modulus = compute_coprime_stride_modulus(
                    node, rvar_cand.box_extents, /*is_gpu_shared=*/true,
                    vn.vec_lanes, ctx.hw, ctx.gtune);
                vn.est_bytes = rvar_cand.box_bytes;
                const FuncNode &const_ref_node =
                    (!anchor_node->root_bounds.empty() && anchor_node->root_bounds[0].is_constant) ?
                        *anchor_node :
                        ctx.dag.nodes[site.common_root_host];
                try_upgrade_to_gpu_shared_async(
                    node, const_ref_node, PlacementKind::ComputeInline, rvar_cand.box_extents,
                    ctx.target, eff_gpu_cfg, ctx.gtune, vn);
                try_attach_register_load_stage_in(
                    ctx.dag, node, cnode, tree.funcs[cnode.topo_index],
                    state.outer_box_of[cnode.topo_index], eff_gpu_cfg, ctx.gtune, vn);
                spec.stagings.push_back(std::move(vn));
                state.reserve_gpu_shared(site.common_root_host, anchor_node->topo_index, anchor_node->topo_index, rvar_cand.box_bytes);
                return true;
            }
            spec.placement = PlacementKind::ComputeInline;
            return true;
        }
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = site.lcp[rvar_cand.lcp_pos].func_name;
        spec.compute_at_var = site.lcp[rvar_cand.lcp_pos].var_name;
        spec.memory_type = MemoryType::GPUShared;
        bound_direct_rvar_dim0(spec, ctx.dag, node, site.read_sites, rvar_cand.box_extents);
        state.reserve_gpu_shared(site.common_root_host, site.idx, rvar_owner_idx, rvar_cand.box_bytes);
        state.rvar_box_of[site.idx] = rvar_cand.box_extents;
        state.rvar_scope_key_of[site.idx] =
            site.lcp[rvar_cand.lcp_pos].func_name + "." + site.lcp[rvar_cand.lcp_pos].var_name;
        commit_nested(state, tree, eff_ctx, site, rvar_cand.lcp_pos, rvar_cand.box_extents, rvar_cand.box_extents);
        return true;
    }
    return false;
}

// 2. Law 1 & Law 2 — Block-Level `MemoryType::Register` Contraction Promotion (Checked BEFORE
//    `GPUThread` placement so `pg_ro` stays *outside* `GPUThread` for cooperative `GPUShared` /
//    `GPUSharedAsync` `.in()` operand panels of GEMM / convolution contractions).
bool try_place_gpu_block_register(PlacementState &state,
                                  ScheduleTree &tree,
                                  const PlacementContext &ctx,
                                  const PlacementContext &eff_ctx,
                                  const LatticeSite &site,
                                  int innermost_block_pos) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const GPUCandidateConfig &eff_gpu_cfg = eff_ctx.gpu_cfg;
    const FuncNode &cnode0 = ctx.dag.nodes[site.read_sites[0].first];
    const FuncScheduleSpec &cspec0 = tree.funcs[cnode0.topo_index];
    const int warp = gpu_warp(ctx.hw);
    bool reuse_lane_mode = false;
    uint64_t reuse_cta_threads = static_cast<uint64_t>(warp);
    if (eff_gpu_cfg.prefer_reuse_axis && ctx.gtune.enable_reuse_matrix_axis &&
        node.preferred_reuse_lane_dim >= 0 &&
        node.root_bounds.size() >= 3 &&
        cnode0.root_bounds.size() == node.root_bounds.size() &&
        static_cast<size_t>(node.preferred_reuse_lane_dim) < site.prop_outer_box.size() &&
        site.prop_outer_box[node.preferred_reuse_lane_dim] >= 8) {
        reuse_lane_mode = true;
        StageDimsInfo cdims = extract_stage_dims(cnode0, ctx.trace, 0);
        TensorTilePlan tplan = solve_gpu_nd_contraction_plan(
            cnode0, cdims, ctx.hw, ctx.gpu_cfg, ctx.gtune);
        if (tplan.valid) {
            reuse_cta_threads = static_cast<uint64_t>(
                tplan.lane_width * tplan.warp_y * tplan.warp_z);
        } else {
            reuse_lane_mode = false;
        }
        for (size_t d = 0; reuse_lane_mode && d < cnode0.root_bounds.size(); ++d) {
            if (site.prop_outer_box[d] > 1 &&
                (!cnode0.root_bounds[d].is_constant ||
                 (cnode0.root_bounds[d].extent_est % site.prop_outer_box[d]) != 0)) {
                reuse_lane_mode = false;
                break;
            }
        }
    }
    const bool spatial_block_mode =
        (!reuse_lane_mode &&
         node.root_bounds.size() >= 2 &&
         site.prop_outer_box.size() >= 2 &&
         node.root_bounds[0].extent_est > 4 &&
         cnode0.root_bounds[0].is_constant &&
         cnode0.root_bounds[1].is_constant &&
         site.prop_outer_box[0] >= eff_gpu_cfg.bx &&
         site.prop_outer_box[1] >= eff_gpu_cfg.by &&
         (site.prop_outer_box[0] % (std::max)(1, eff_gpu_cfg.bx)) == 0 &&
         (site.prop_outer_box[1] % (std::max)(1, eff_gpu_cfg.by)) == 0 &&
         (cnode0.root_bounds[0].extent_est % site.prop_outer_box[0]) == 0 &&
         (cnode0.root_bounds[1].extent_est % site.prop_outer_box[1]) == 0);

    bool can_block_register =
        ((reuse_lane_mode || spatial_block_mode) &&
         cnode0.topo_index == site.common_root_host &&
         cspec0.placement == PlacementKind::ComputeRoot &&
         cnode0.root_bounds.size() == node.root_bounds.size() &&
         outgoing_edges_spatially_thread_private(ctx.dag, node) &&
         !any_outgoing_edge_has_gather(ctx.dag, node));
    if (can_block_register && !reuse_lane_mode) {
        for (size_t d = 2; d < node.root_bounds.size(); ++d) {
            if (site.prop_outer_box[d] > 1 && !node.root_bounds[d].is_constant) {
                can_block_register = false;
                break;
            }
        }
    }
    if (can_block_register) {
        for (int s = 0; s < num_func_stages(node); ++s) {
            StageDimsInfo sd = extract_stage_dims(node, ctx.trace, s);
            const StageAnalysis *sa = find_stage_analysis(node, s);
            if (sd.pure_dims.size() != node.root_bounds.size() ||
                (sa && (sa->has_scatter_store || sa->has_sequential_self_dep))) {
                can_block_register = false;
                break;
            }
        }
    }
    const uint64_t threads_per_blk =
        reuse_lane_mode ?
            reuse_cta_threads :
            (static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.bx)) *
             static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.by)));
    if (can_block_register &&
        site.outer_box_bytes / threads_per_blk <= static_cast<uint64_t>(ctx.gtune.gpu_thread_local_max_bytes)) {
        const std::vector<std::string> p_args = get_pure_storage_args(node);
        if (p_args.size() == site.prop_outer_box.size()) {
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = site.lcp[innermost_block_pos].func_name;
            spec.compute_at_var = site.lcp[innermost_block_pos].var_name;
            spec.memory_type = MemoryType::Register;
            for (size_t d = 0; d < p_args.size(); ++d) {
                spec.bound_extents.push_back(
                    BoundExtentSpec{p_args[d], static_cast<int>((std::max)(int64_t{1}, site.prop_outer_box[d]))});
            }
            commit_nested(state, tree, eff_ctx, site, innermost_block_pos, site.prop_outer_box, site.prop_outer_box);
            return true;
        }
    }
    return false;
}

// 3. Per-thread (`GPUThread`) `MemoryType::Register` fusion (Law 1: Pure Byte-Capacity Residency).
//    Fires on `InnerSubtileComputeAt`, whenever a producer is 100% thread-private (`pointwise_thread_private`
//    with zero cross-thread stencil sharing, e.g. structure-tensor products or per-pixel maxima, or
//    thread-private associative reductions), or when its block footprint
//    exceeds `gpu_shared_budget`. Never promote raw-input boundary wrappers (`is_pure_input_boundary_wrapper`)
//    into thread registers with RDom-dilated symbolic bounds; fall back to `ComputeInline` for them.
bool try_place_gpu_thread_register(PlacementState &state,
                                   ScheduleTree &tree,
                                   const PlacementContext &ctx,
                                   const PlacementContext &eff_ctx,
                                   const LatticeSite &site,
                                   int innermost_block_pos,
                                   int innermost_thread_pos,
                                   bool gpu_shared_stages_ok,
                                   bool has_scatter_or_seq,
                                   bool is_boundary_wrap,
                                   int block_death_step) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const GPUCandidateConfig &eff_gpu_cfg = eff_ctx.gpu_cfg;
    const bool pointwise_thread_private =
        !has_scatter_or_seq &&
        !is_boundary_wrap &&
        innermost_thread_pos >= 0 &&
        site.lcp[innermost_thread_pos].func_name == ctx.dag.nodes[site.common_root_host].name &&
        node.root_bounds.size() <= ctx.dag.nodes[site.common_root_host].root_bounds.size() &&
        outgoing_edges_spatially_thread_private(ctx.dag, node) &&
        !any_outgoing_edge_has_gather(ctx.dag, node);
    const bool block_exceeds_shared =
        (innermost_block_pos < 0 ||
         !state.can_fit_gpu_shared(site.common_root_host, site.idx, block_death_step, site.outer_box_bytes) ||
         num_func_stages(node) > 2 ||
         (eff_gpu_cfg.prefer_reuse_axis && num_func_stages(node) >= 2 && node.preferred_reuse_lane_dim >= 0));
    if (!(node.is_wrapper && node.producers.empty()) &&
        !is_boundary_wrap &&
        (state.lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt ||
         block_exceeds_shared || pointwise_thread_private) &&
        innermost_thread_pos >= 0 && gpu_shared_stages_ok) {
        std::vector<int64_t> thread_box(node.root_bounds.size(), 1);
        std::vector<bool> thread_dim_const(node.root_bounds.size(), true);
        std::vector<bool> cons_dim_const_all(node.root_bounds.size(), true);
        uint64_t max_threads_in_block = 1;
        bool consumer_has_nonconst_rdom = false;
        for (const auto &[c_idx, c_st] : site.read_sites) {
            const FuncNode &cnode = ctx.dag.nodes[c_idx];
            const FuncScheduleSpec &cspec = tree.funcs[c_idx];
            if (const StageAnalysis *csa = find_stage_analysis(cnode, c_st)) {
                for (const DimBound &rv : csa->rvars) {
                    if (!rv.is_constant) {
                        consumer_has_nonconst_rdom = true;
                        break;
                    }
                }
            }
            std::vector<int64_t> c_tbox;
            std::vector<bool> c_dim_const;
            compute_gpu_per_thread_consumer_box(
                cnode, cspec, state.outer_box_of[c_idx], eff_gpu_cfg, c_tbox, c_dim_const);
            const uint64_t bx_u = static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.bx));
            const uint64_t by_u = static_cast<uint64_t>((std::max)(1, eff_gpu_cfg.by));
            max_threads_in_block = (std::max)(max_threads_in_block, bx_u * by_u);
            std::vector<int64_t> pb = compute_exact_producer_box_extents(ctx.dag, node, cnode, c_tbox);
            bool affine_same_rank = !consumer_has_nonconst_rdom &&
                                    (c_dim_const.size() >= node.root_bounds.size()) &&
                                    outgoing_edges_spatially_thread_private(ctx.dag, node);
            for (const EdgeFootprint &ef : cnode.incoming_edges) {
                if (ef.producer_name == node.name &&
                    (ef.has_data_dependent_gather || ef.is_downsample ||
                     ef.is_upsample || ef.binds_rvar_to_pure_dim)) {
                    affine_same_rank = false;
                    break;
                }
            }
            for (size_t d = 0; d < thread_box.size() && d < pb.size(); ++d) {
                thread_box[d] = (std::max)(thread_box[d], pb[d]);
                const bool dim_matches_cons =
                    (affine_same_rank && d < c_dim_const.size() && c_dim_const[d] &&
                     d < cnode.root_bounds.size() &&
                     (node.root_bounds[d].extent_est == cnode.root_bounds[d].extent_est ||
                      (d >= 2 && pb[d] <= 4 && node.root_bounds[d].extent_est <= 4)));
                if (!dim_matches_cons) {
                    cons_dim_const_all[d] = false;
                }
                if (pb[d] > 1 && !node.root_bounds[d].is_constant && !dim_matches_cons) {
                    thread_dim_const[d] = false;
                }
            }
        }
        const uint64_t thread_box_bytes = compute_box_bytes(node, thread_box);
        const bool thread_recompute_ok =
            (static_cast<double>(max_threads_in_block) * static_cast<double>(thread_box_bytes) <=
             ctx.gtune.gpu_thread_local_max_recompute *
                 static_cast<double>((std::max)(uint64_t{1}, site.outer_box_bytes)));
        const std::vector<std::string> p_args = get_pure_storage_args(node);
        bool all_thread_dims_const = (p_args.size() == thread_box.size() && p_args.size() == node.root_bounds.size());
        if (all_thread_dims_const) {
            for (size_t d = 0; d < thread_box.size(); ++d) {
                if (thread_box[d] > 1 && !thread_dim_const[d]) {
                    all_thread_dims_const = false;
                    break;
                }
            }
        }
        // Only place inside `GPUThread` when all non-unit per-thread extents are compile-time constant
        // so `MemoryType::Register` succeeds (otherwise `MemoryType::Auto` spills to massive `global_alloc` VRAM).
        // Attach `.bound_extent()` on every pure dim whose required box comes solely from constant
        // per-thread consumer splits (ignoring `node`'s own RDom, which does not widen pure bounds),
        // preventing unprovable host-only error assertions inside GPU PTX kernels.
        if (!has_scatter_or_seq && all_thread_dims_const &&
            thread_box_bytes <= static_cast<uint64_t>(ctx.gtune.gpu_thread_local_max_bytes) &&
            thread_recompute_ok) {
            spec.placement = PlacementKind::ComputeAt;
            spec.compute_at_func = site.lcp[innermost_thread_pos].func_name;
            spec.compute_at_var = site.lcp[innermost_thread_pos].var_name;
            spec.memory_type = MemoryType::Register;
            if (!consumer_has_nonconst_rdom) {
                for (size_t d = 0; d < p_args.size(); ++d) {
                    if (thread_box[d] <= 1 || node.root_bounds[d].is_constant || cons_dim_const_all[d]) {
                        spec.bound_extents.push_back(
                            BoundExtentSpec{p_args[d], static_cast<int>((std::max)(int64_t{1}, thread_box[d]))});
                    }
                }
            }
            commit_nested(state, tree, eff_ctx, site, innermost_thread_pos, site.prop_outer_box, thread_box);
            return true;
        }
    }
    return false;
}

// 4. Block-level `GPUShared` tile at the innermost `GPUBlock` loop, optionally staging shared->register loads for its consumers.
bool try_place_gpu_block_shared(PlacementState &state,
                                ScheduleTree &tree,
                                const PlacementContext &ctx,
                                const PlacementContext &eff_ctx,
                                const LatticeSite &site,
                                int innermost_block_pos,
                                int block_death_step) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const GPUCandidateConfig &eff_gpu_cfg = eff_ctx.gpu_cfg;
    if (!(node.is_wrapper && node.producers.empty()) &&
        state.can_fit_gpu_shared(site.common_root_host, site.idx, block_death_step, site.outer_box_bytes)) {
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = site.lcp[innermost_block_pos].func_name;
        spec.compute_at_var = site.lcp[innermost_block_pos].var_name;
        spec.memory_type = MemoryType::GPUShared;
        state.reserve_gpu_shared(site.common_root_host, site.idx, block_death_step, site.outer_box_bytes);
        commit_nested(state, tree, eff_ctx, site, innermost_block_pos, site.prop_outer_box, site.prop_outer_box);
        // When this `GPUShared` tile feeds realized consumers with an unrolled `RVar` dim-0
        // split (e.g. a depthwise -> pointwise convolution) or a 2D stencil window on an
        // unrolled thread tile (e.g. a gradient feeding a 3x3 box sum), stage shared->register loads via
        // `Register` `WrapEdge`. Multi-consumer `ComputeAt` tiles use `f.in()` (`consumer_funcs`
        // empty) so Halide never rejects partial wrapper definitions across inlined siblings.
        if (ctx.gtune.enable_two_level_in_staging && !site.read_sites.empty() &&
            node.num_tuple_elements == 1 && node.root_bounds.size() <= 4) {
            std::vector<int> distinct_cons;
            std::set<int> seen_cons_idx;
            for (const auto &[c_idx_rs, _] : site.read_sites) {
                if (seen_cons_idx.insert(c_idx_rs).second) {
                    distinct_cons.push_back(c_idx_rs);
                }
            }
            for (int c_idx_rs : distinct_cons) {
                const FuncNode &cnode = ctx.dag.nodes[c_idx_rs];
                const FuncScheduleSpec &cspec = tree.funcs[cnode.topo_index];
                StagingSpec reg_vn;
                reg_vn.kind = StagingKind::WrapEdge;
                reg_vn.consumer_funcs.push_back(cnode.name);
                reg_vn.anchor_func = site.lcp[innermost_block_pos].func_name;
                reg_vn.compute_at_var = site.lcp[innermost_block_pos].var_name;
                reg_vn.memory_type = MemoryType::GPUShared;
                try_attach_register_load_stage_in(
                    ctx.dag, node, cnode, cspec, state.outer_box_of[cnode.topo_index],
                    eff_gpu_cfg, ctx.gtune, reg_vn);
                if (reg_vn.stage_loads_in_registers && !reg_vn.reg_compute_at_var.empty()) {
                    reg_vn.memory_type = MemoryType::Register;
                    if (reg_vn.anchor_func == site.lcp[innermost_block_pos].func_name &&
                        reg_vn.compute_at_var == site.lcp[innermost_block_pos].var_name) {
                        bool on_cnode_stage = false;
                        for (const StageScheduleSpec &cst : cspec.stages) {
                            for (const SplitDirective &sp : cst.splits) {
                                if (sp.is_rvar && sp.outer_var == reg_vn.reg_compute_at_var) {
                                    on_cnode_stage = true;
                                    break;
                                }
                            }
                        }
                        reg_vn.anchor_func =
                            (!on_cnode_stage &&
                             cspec.placement == PlacementKind::ComputeAt &&
                             cspec.memory_type == MemoryType::Register &&
                             !cspec.compute_at_func.empty()) ?
                                cspec.compute_at_func :
                                cnode.name;
                        reg_vn.compute_at_var = reg_vn.reg_compute_at_var;
                    }
                    if (distinct_cons.size() >= 2) {
                        // Verify every sibling read site lives at/inside `(reg_vn.anchor_func, reg_vn.reg_compute_at_var)`
                        // before emitting a shared `f.in()` wrapper covering all consumers.
                        bool all_under_reg_anchor = true;
                        for (int other_idx : distinct_cons) {
                            const FuncNode &onode = ctx.dag.nodes[other_idx];
                            const FuncScheduleSpec &ospec = tree.funcs[onode.topo_index];
                            if (onode.name == reg_vn.anchor_func) {
                                continue;
                            }
                            if (ospec.placement != PlacementKind::ComputeAt ||
                                ospec.compute_at_func != reg_vn.anchor_func ||
                                ospec.compute_at_var != reg_vn.reg_compute_at_var) {
                                all_under_reg_anchor = false;
                                break;
                            }
                        }
                        if (!all_under_reg_anchor) {
                            continue;
                        }
                        reg_vn.consumer_funcs.clear();
                    }
                    spec.stagings.push_back(std::move(reg_vn));
                    break;
                }
            }
        }
        return true;
    }
    return false;
}

// 5. `ComputeRoot` global kernel (or `ComputeInline` raw `Input<Buffer>` wrapper), optionally
//    staging stencil/contraction/sublinear-brick reads into `GPUShared`/`GPUSharedAsync` via
//    `Func::in(consumer)` with hardware-parametric vectorized loads & coprime bank padding.
void place_gpu_root_with_in_staging(PlacementState &state,
                                    ScheduleTree &tree,
                                    const PlacementContext &ctx,
                                    const PlacementContext &eff_ctx,
                                    const LatticeSite &site,
                                    int innermost_block_pos,
                                    int block_death_step) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const GPUCandidateConfig &eff_gpu_cfg = eff_ctx.gpu_cfg;
    const bool is_raw_wrap = (node.is_wrapper && node.producers.empty() && can_inline_func(node));
    spec.placement = is_raw_wrap ? PlacementKind::ComputeInline : PlacementKind::ComputeRoot;
    if (eff_gpu_cfg.stage_rvar_in_shared && innermost_block_pos >= 0 && site.read_sites.size() == 1 &&
        (!all_outgoing_edges_pointwise(ctx.dag, node) || is_raw_wrap) &&
        !any_outgoing_edge_has_gather(ctx.dag, node) &&
        state.can_fit_gpu_shared(site.common_root_host, is_raw_wrap ? site.read_sites[0].first : site.idx, block_death_step, site.outer_box_bytes)) {
        const FuncNode &cnode = ctx.dag.nodes[site.read_sites[0].first];
        const FuncNode *anchor_node = ctx.dag.find_node(site.lcp[innermost_block_pos].func_name);
        if (anchor_node != nullptr) {
            StagingSpec vn;
            vn.kind = StagingKind::WrapEdge;
            vn.consumer_funcs.push_back(cnode.name);
            vn.anchor_func = anchor_node->name;
            vn.compute_at_var = site.lcp[innermost_block_pos].var_name;
            vn.memory_type = MemoryType::GPUShared;
            const int64_t p_e0 = !site.prop_outer_box.empty() ? site.prop_outer_box[0] : 1;
            adapt_gpu_shared_in_threads(
                node, ctx.target, ctx.hw, p_e0, eff_gpu_cfg.bx, eff_gpu_cfg.by,
                vn.bx, vn.by, vn.vec_lanes);
            vn.align_modulus = compute_coprime_stride_modulus(
                node, site.prop_outer_box, /*is_gpu_shared=*/true,
                vn.vec_lanes, ctx.hw, ctx.gtune);
            vn.est_bytes = site.outer_box_bytes;
            try_upgrade_to_gpu_shared_async(
                node, *anchor_node, spec.placement, site.prop_outer_box,
                ctx.target, eff_gpu_cfg, ctx.gtune, vn);
            try_attach_register_load_stage_in(
                ctx.dag, node, cnode, tree.funcs[cnode.topo_index],
                state.outer_box_of[cnode.topo_index], eff_gpu_cfg, ctx.gtune, vn);
            spec.stagings.push_back(std::move(vn));
            state.reserve_gpu_shared(site.common_root_host, is_raw_wrap ? cnode.topo_index : site.idx, block_death_step, site.outer_box_bytes);
        }
    }
    if (!is_raw_wrap) {
        place_at_root(state, tree, ctx, site.idx);
    }
}

// Places producer `idx` along the GPU dominance lattice (`RVar` panel `GPUShared` ->
// `GPUThread` local -> `GPUBlock` `GPUShared` -> `ComputeRoot` with optional `Func::in()` `GPUShared`)
// and populates its stage schedules, scopes, and shared-memory accounting.

}  // namespace

void place_producer_on_gpu_lattice(PlacementState &state,
                                   ScheduleTree &tree,
                                   const PlacementContext &ctx,
                                   const LatticeSite &site) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];

    int innermost_block_pos = -1;
    int innermost_thread_pos = -1;
    for (int k = 0; k < static_cast<int>(site.lcp.size()); ++k) {
        if (site.lcp[k].annotation == LoopAnnotation::GPUBlock) {
            innermost_block_pos = k;
        } else if (site.lcp[k].annotation == LoopAnnotation::GPUThread ||
                   site.lcp[k].annotation == LoopAnnotation::GPULane) {
            innermost_thread_pos = k;
        }
    }

    bool gpu_shared_stages_ok = true;
    for (int s = 0; s < num_func_stages(node); ++s) {
        StageDimsInfo sd = extract_stage_dims(node, ctx.trace, s);
        const StageAnalysis *sa = find_stage_analysis(node, s);
        if (sd.pure_dims.empty() || (sa && sa->has_sequential_self_dep)) {
            gpu_shared_stages_ok = false;
            break;
        }
    }

    // Invariant 1: Hoist loop-invariant producers (`outer_box >= root_box` across >1 blocks) to `ComputeRoot`.
    uint64_t n_gpu_blocks = 1ULL;
    if (should_hoist_invariant_producer_to_root(
            state, ctx.dag, node, site.common_root_host, site.outer_box_bytes, &site.prop_outer_box, /*is_gpu=*/true, &n_gpu_blocks)) {
        place_at_root(state, tree, ctx, site.idx);
        return;
    }

    const auto [host_eff_bx, host_eff_by] =
        extract_effective_gpu_threads(tree.funcs[site.common_root_host], ctx.gpu_cfg);
    GPUCandidateConfig eff_gpu_cfg = ctx.gpu_cfg;
    eff_gpu_cfg.bx = host_eff_bx;
    eff_gpu_cfg.by = host_eff_by;
    const PlacementContext eff_ctx = ctx.with_gpu_cfg(eff_gpu_cfg);

    if (innermost_block_pos >= 0 && gpu_shared_stages_ok &&
        try_place_gpu_rvar_panel(state, tree, ctx, eff_ctx, site, innermost_block_pos)) {
        return;
    }
    if (innermost_block_pos >= 0 && gpu_shared_stages_ok && num_func_stages(node) >= 2 &&
        site.read_sites.size() == 1 && eff_gpu_cfg.rdom_strategy == RDomStrategy::RegisterAccum &&
        try_place_gpu_block_register(state, tree, ctx, eff_ctx, site, innermost_block_pos)) {
        return;
    }
    const bool has_scatter_or_seq = has_slide_hazard(node);
    const int block_death_step = compute_gpu_shared_death_step(ctx.dag, tree, site.common_root_host, site.idx, site.read_sites);
    const bool is_boundary_wrap =
        is_pure_input_boundary_wrapper(ctx.dag, node, total_node_alu_ops(node), (std::max)(24, ctx.gtune.max_inlined_ast_ops / 2));
    if (try_place_gpu_thread_register(state, tree, ctx, eff_ctx, site, innermost_block_pos, innermost_thread_pos,
                                      gpu_shared_stages_ok, has_scatter_or_seq, is_boundary_wrap, block_death_step)) {
        return;
    }

    // 4. Block-Level `GPUShared` Tile:
    // Skip `GPUShared` for zero-cross-thread-reuse 1:1 pointwise inlineable stages (where threads
    // never share elements across the CTA), avoiding pointless shared allocations and `__syncthreads()`.
    const bool zero_cross_thread_reuse_1to1 =
        !has_scatter_or_seq && num_func_stages(node) <= 1 &&
        node.root_bounds.size() == ctx.dag.nodes[site.common_root_host].root_bounds.size() &&
        all_outgoing_edges_pointwise(ctx.dag, node) &&
        !any_outgoing_edge_has_gather(ctx.dag, node) &&
        max_outgoing_stencil_span(ctx.dag, node, 0) <= 1 &&
        max_outgoing_stencil_span(ctx.dag, node, 1) <= 1 &&
        can_inline_func(node) && total_node_alu_ops(node) <= ctx.gtune.max_inlined_ast_ops;
    if (zero_cross_thread_reuse_1to1 && !(node.is_wrapper && node.producers.empty())) {
        spec.placement = PlacementKind::ComputeInline;
        return;
    }
    if (innermost_block_pos >= 0 && gpu_shared_stages_ok &&
        try_place_gpu_block_shared(state, tree, ctx, eff_ctx, site, innermost_block_pos, block_death_step)) {
        return;
    }

    // If a derived input-boundary wrapper (`select(clamp(...))` over an input buffer) did not fit
    // in `GPUShared`, inline it directly into its consumer instead of launching a separate global
    // kernel; raw `ImageParam` wrappers continue to step 5 so they can emit `WrapEdge` panels.
    if (is_boundary_wrap && !(node.is_wrapper && node.producers.empty()) && can_inline_func(node)) {
        spec.placement = PlacementKind::ComputeInline;
        return;
    }

    place_gpu_root_with_in_staging(state, tree, ctx, eff_ctx, site, innermost_block_pos, block_death_step);
}

// Loop positions in the consumers' common scope path `lcp` that anchor CPU nested placements:
// the innermost parallel loop `par_pos` (or the outermost loop), the scanline loop `yi_pos`
// directly inside it, and the innermost serial x-tile loop `xo_pos` (-1 when absent).

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
