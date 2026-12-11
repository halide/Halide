#include "synthesis/Storage.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "schedule/State.h"
#include "synthesis/CandidateConfig.h"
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

struct CPUAnchorScopes {
    int par_pos = 0;
    int yi_pos = -1;
    int xo_pos = -1;
};

CPUAnchorScopes find_cpu_anchor_scopes(const std::vector<ScopeEntry> &lcp, const FuncNode &node) {
    int par_pos = -1;
    for (int k = 0; k < static_cast<int>(lcp.size()); ++k) {
        if (lcp[k].annotation == LoopAnnotation::Parallel) {
            par_pos = k;
        }
    }
    if (par_pos < 0) {
        par_pos = 0;
    }

    const std::string &anchor_func = lcp[par_pos].func_name;
    int yi_pos = -1;
    int xo_pos = -1;
    // `yi_pos` for `SlidingRing` must be the immediate outer scanline loop `par_pos + 1`
    // (never inside an unfused `pg_xo` tile loop, which would re-warm the ring buffer per X-tile).
    if (par_pos + 1 < static_cast<int>(lcp.size()) &&
        lcp[par_pos + 1].func_name == anchor_func &&
        !lcp[par_pos + 1].is_rvar &&
        lcp[par_pos + 1].annotation == LoopAnnotation::Serial &&
        lcp[par_pos + 1].var_name.find(kVecTileOuterPrefix) != 0) {
        yi_pos = par_pos + 1;
    }
    const bool has_rvar_func_prod = node.has_nonwrapper_rvar_producer;
    for (int k = par_pos + 1; k < static_cast<int>(lcp.size()); ++k) {
        if (lcp[k].func_name != anchor_func || is_parallel_like_annotation(lcp[k].annotation)) {
            break;
        }
        if (!lcp[k].is_rvar && lcp[k].annotation == LoopAnnotation::Serial &&
            (lcp[k].var_name.find(kVecTileOuterPrefix) == 0 ||
             (!has_rvar_func_prod && lcp[k].var_name.find(kChannelTileOuterPrefix) == 0) ||
             (yi_pos >= 0 && k > yi_pos && (has_rvar_func_prod ? lcp[k].var_name.find(kChannelTileOuterPrefix) != 0 : true)))) {
            xo_pos = k;
        }
    }
    return {par_pos, yi_pos, xo_pos};
}

// 1. Update-stage `RVar` / `ro` producer slice fusion & Uniform Input Edge Staging (Invariants 2 + 7).
bool try_place_cpu_rvar_slice(PlacementState &state,
                              ScheduleTree &tree,
                              const PlacementContext &ctx,
                              const LatticeSite &site,
                              int par_pos) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const bool is_raw_cpu_in_wrap = (node.is_wrapper && node.producers.empty() && ctx.cpu_cfg.rvar_chunk > 0);
    RVarFusionCandidate rvar_cand = find_rvar_fusion_candidate(
        state, ctx.dag, node, site.read_sites, site.lcp, par_pos,
        site.outer_box_bytes, is_raw_cpu_in_wrap, ctx.gtune);
    if (rvar_cand.valid &&
        state.active_l2_per_root[site.common_root_host] + rvar_cand.box_bytes <= state.budgets.l2_budget) {
        if (is_raw_cpu_in_wrap && site.read_sites.size() == 1 &&
            rvar_cand.box_bytes <= state.budgets.stack_budget) {
            const FuncNode &cnode = ctx.dag.nodes[site.read_sites[0].first];
            if (cnode.name == site.lcp[rvar_cand.lcp_pos].func_name) {
                spec.placement = PlacementKind::ComputeInline;
                StagingSpec vn;
                vn.kind = StagingKind::WrapEdge;
                vn.consumer_funcs.push_back(cnode.name);
                vn.anchor_func = cnode.name;
                vn.compute_at_var = site.lcp[rvar_cand.lcp_pos].var_name;
                vn.memory_type = MemoryType::Stack;
                vn.hoist_storage = false;
                vn.vec_lanes = natural_vector_lanes(node, ctx.hw);
                vn.align_modulus = compute_coprime_stride_modulus(
                    node, rvar_cand.box_extents, /*is_gpu_shared=*/false,
                    vn.vec_lanes, ctx.hw, ctx.gtune);
                vn.est_bytes = rvar_cand.box_bytes;
                spec.stagings.push_back(std::move(vn));
                return true;
            }
        }
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = site.lcp[rvar_cand.lcp_pos].func_name;
        spec.compute_at_var = site.lcp[rvar_cand.lcp_pos].var_name;
        spec.memory_type = (rvar_cand.box_bytes <= state.budgets.stack_budget) ?
                               MemoryType::Stack :
                               MemoryType::Auto;
        spec.hoist_storage = (spec.memory_type != MemoryType::Stack);
        if (spec.memory_type == MemoryType::Stack) {
            bound_direct_rvar_dim0(spec, ctx.dag, node, site.read_sites, rvar_cand.box_extents);
        }
        state.active_l2_per_root[site.common_root_host] += rvar_cand.box_bytes;
        state.rvar_box_of[site.idx] = rvar_cand.box_extents;
        state.rvar_scope_key_of[site.idx] =
            site.lcp[rvar_cand.lcp_pos].func_name + "." + site.lcp[rvar_cand.lcp_pos].var_name;
        commit_nested(state, tree, ctx, site, rvar_cand.lcp_pos, rvar_cand.box_extents, rvar_cand.box_extents);
        return true;
    }
    return false;
}

// Producer box required by the consumers' inner x-tile (`xo_pos`) iteration: the root host's
// per-task tile extents (widened along dim 0 when a `pg_do` loop sits inside `xo`), or the
// configured unrolled micro-tile when the host has no tile extents.
std::vector<int64_t> inner_xo_producer_box(const ScheduleTree &tree,
                                           const PlacementContext &ctx,
                                           const LatticeSite &site,
                                           int xo_pos,
                                           const std::string &anchor_func) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    std::vector<int64_t> xo_prod_box(node.root_bounds.size(), 1);
    const int natural_v = natural_vector_lanes(node, ctx.hw);
    const FuncScheduleSpec &host_spec = tree.funcs[site.common_root_host];
    std::vector<int64_t> xo_cons_box(ctx.dag.nodes[site.common_root_host].root_bounds.size(), 1);
    if (!host_spec.tile_extents.empty()) {
        for (size_t d = 0; d < xo_cons_box.size() && d < host_spec.tile_extents.size(); ++d) {
            xo_cons_box[d] = (std::max)(int64_t{1}, static_cast<int64_t>(host_spec.tile_extents[d]));
        }
        bool do_is_inner_to_xo = false;
        for (size_t j = static_cast<size_t>(xo_pos) + 1; j < site.lcp.size(); ++j) {
            if (site.lcp[j].func_name == anchor_func && site.lcp[j].var_name.find(kChannelTileOuterPrefix) == 0) {
                do_is_inner_to_xo = true;
                break;
            }
        }
        if (do_is_inner_to_xo && !xo_cons_box.empty()) {
            xo_cons_box[0] = (std::max)(xo_cons_box[0], ctx.dag.nodes[site.common_root_host].root_bounds[0].extent_est);
        }
    } else {
        if (!xo_cons_box.empty()) {
            xo_cons_box[0] = (std::max)(8, natural_v * (std::max)(1, ctx.cpu_cfg.unroll_x));
        }
        if (xo_cons_box.size() >= 2 && ctx.cpu_cfg.unroll_y > 1) {
            xo_cons_box[1] = ctx.cpu_cfg.unroll_y;
        }
        if (xo_cons_box.size() >= 3 && ctx.cpu_cfg.unroll_c > 1) {
            xo_cons_box[2] = ctx.cpu_cfg.unroll_c;
        }
    }
    for (const auto &[c_idx, _] : site.read_sites) {
        auto pb = compute_exact_producer_box_extents(ctx.dag, node, ctx.dag.nodes[c_idx], xo_cons_box);
        for (size_t d = 0; d < xo_prod_box.size() && d < pb.size(); ++d) {
            xo_prod_box[d] = (std::max)(xo_prod_box[d], pb[d]);
        }
    }
    return xo_prod_box;
}

// Precomputed CPU lattice metrics for one producer node: transitive scanline box, ring-buffer
// bytes, recomputation guard, and subtile/sliding eligibility flags.
struct CPULatticeMetrics {
    std::vector<int64_t> yi_prod_box;
    uint64_t yi_row_bytes = 0;
    uint64_t ring_bytes = 0;
    uint64_t steady_ring_l1_bytes = 0;
    uint64_t root_bytes_u64 = 1;
    int64_t max_span_y = 1;
    bool can_slide_func = false;
    bool can_subtile_func = false;
    bool zero_spatial_halo = false;
    bool coarse_recompute_excess = false;
    bool non_monotonic = false;
    bool prefer_scanline_for_rvar_control = false;
};

CPULatticeMetrics compute_cpu_lattice_metrics(const PlacementState &state,
                                              const PlacementContext &ctx,
                                              const LatticeSite &site,
                                              const CPUAnchorScopes &anchors,
                                              int64_t alu_ops,
                                              uint64_t n_host_tasks) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    CPULatticeMetrics m;

    // Transitive cold-start row span `yi_prod_box` reflects cumulative multi-stage stencil warm-up
    // (`1 + sum_halo_y`) rather than a single edge's footprint.
    m.yi_prod_box.assign(node.root_bounds.size(), 1);
    for (const auto &[c_idx, _] : site.read_sites) {
        const std::vector<int64_t> &yi_cbox = !state.yi_box_of[c_idx].empty() ?
                                                  state.yi_box_of[c_idx] :
                                                  state.outer_box_of[c_idx];
        auto pb = compute_exact_producer_box_extents(ctx.dag, node, ctx.dag.nodes[c_idx], yi_cbox);
        for (size_t d = 0; d < m.yi_prod_box.size() && d < pb.size(); ++d) {
            m.yi_prod_box[d] = (std::max)(m.yi_prod_box[d], pb[d]);
        }
    }
    m.yi_row_bytes = compute_box_bytes(node, m.yi_prod_box);

    // Law 1 (Memory Placement & Staging Law): Halide's `SlidingWindow` supports multi-stage Funcs
    // whenever no update stage scatters or carries a sequential self-dependency along the slide axis.
    m.can_slide_func = !has_slide_hazard(node) && !is_extern_func(node);
    const uint64_t yi_trips =
        (anchors.yi_pos > anchors.par_pos && anchors.yi_pos < static_cast<int>(site.lcp.size())) ?
            static_cast<uint64_t>((std::max)(int64_t{1}, site.lcp[anchors.yi_pos].trip_count_est)) :
            uint64_t{1};
    m.max_span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
    m.zero_spatial_halo = (max_outgoing_stencil_span(ctx.dag, node, 0) <= 1 && m.max_span_y <= 1);
    const bool work_conserving_multistage =
        (site.read_sites.size() == 1 && !any_outgoing_edge_has_gather(ctx.dag, node) &&
         (m.zero_spatial_halo ||
          (m.yi_row_bytes < site.outer_box_bytes &&
           static_cast<double>(yi_trips) * static_cast<double>(m.yi_row_bytes) <=
               ctx.gtune.rvar_fusion_max_recompute_ratio *
                   static_cast<double>((std::max)(uint64_t{1}, site.outer_box_bytes)))));
    m.can_subtile_func = (num_func_stages(node) <= 1) ||
                         (site.read_sites.size() == 1 && all_outgoing_edges_pointwise(ctx.dag, node)) ||
                         work_conserving_multistage;

    m.root_bytes_u64 = static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_bytes));
    const uint64_t total_tiled_bytes = saturating_mul_u64(n_host_tasks, site.outer_box_bytes);
    const double tiled_to_root_ratio =
        static_cast<double>(total_tiled_bytes) / static_cast<double>((std::max)(uint64_t{1}, m.root_bytes_u64));
    m.coarse_recompute_excess =
        (node.estimated_root_points >= ctx.gtune.coarse_recompute_min_points &&
         ((num_func_stages(node) > 1 && tiled_to_root_ratio > ctx.gtune.coarse_recompute_multistage_ratio) ||
          (alu_ops >= ctx.gtune.coarse_recompute_heavy_alu_ops &&
           tiled_to_root_ratio > ctx.gtune.coarse_recompute_heavy_ratio) ||
          tiled_to_root_ratio > ctx.gtune.coarse_recompute_max_ratio));

    const FuncTraceSummary *ts = find_trace_summary(ctx.trace, node.name);
    m.non_monotonic = ts && ts->has_non_monotonic_access;

    std::vector<int64_t> ring_box = site.prop_outer_box;
    std::vector<int64_t> steady_ring_box = site.prop_outer_box;
    if (!m.non_monotonic && m.can_slide_func && ring_box.size() >= 2) {
        const int64_t warmup_rows = (std::max)(m.yi_prod_box[1], m.max_span_y + 1);
        const int64_t fold_rows = next_power_of_two_int((std::max)(int64_t{2}, warmup_rows));
        ring_box[1] = (std::min)(ring_box[1], fold_rows);
        steady_ring_box[1] = (std::min)(steady_ring_box[1], (std::max)(int64_t{2}, m.max_span_y));
    }
    m.ring_bytes = compute_box_bytes(node, ring_box);
    m.steady_ring_l1_bytes = compute_box_bytes(node, steady_ring_box);

    for (const StageAnalysis &sa_chk : node.stages) {
        if (sa_chk.has_pure_invariant_rvar_control) {
            m.prefer_scanline_for_rvar_control = true;
            break;
        }
    }
    return m;
}

// 2. Inner X-subtile placement (`compute_at(anchor, xo)`) for L1-resident pointwise/1D strips.
bool try_place_cpu_inner_xo(PlacementState &state,
                            ScheduleTree &tree,
                            const PlacementContext &ctx,
                            const LatticeSite &site,
                            const CPUAnchorScopes &anchors,
                            const CPULatticeMetrics &m) {
    if (m.coarse_recompute_excess ||
        state.lattice_level != DominanceLatticeLevel::InnerSubtileComputeAt ||
        anchors.xo_pos <= anchors.par_pos || !m.can_subtile_func || m.max_span_y != 1 ||
        m.prefer_scanline_for_rvar_control) {
        return false;
    }

    const FuncNode &node = ctx.dag.nodes[site.idx];
    const std::string &anchor_func = site.lcp[anchors.par_pos].func_name;
    const std::vector<int64_t> xo_prod_box =
        inner_xo_producer_box(tree, ctx, site, anchors.xo_pos, anchor_func);
    const uint64_t inner_xo_bytes = compute_box_bytes(node, xo_prod_box);
    const uint64_t enclose_above_xo_bytes =
        (anchors.yi_pos > anchors.par_pos) ? m.yi_row_bytes : site.outer_box_bytes;
    if (!(inner_xo_bytes < enclose_above_xo_bytes && inner_xo_bytes <= state.budgets.l1_budget)) {
        return false;
    }

    FuncScheduleSpec &spec = tree.funcs[site.idx];
    if (inner_xo_bytes <= state.budgets.stack_budget) {
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = anchor_func;
        spec.compute_at_var = site.lcp[anchors.xo_pos].var_name;
        spec.memory_type = MemoryType::Stack;
    } else {
        spec.placement = PlacementKind::StoreAtComputeAt;
        spec.store_at_func = anchor_func;
        spec.store_at_var = site.lcp[anchors.par_pos].var_name;
        spec.compute_at_func = anchor_func;
        spec.compute_at_var = site.lcp[anchors.xo_pos].var_name;
        spec.hoist_storage = true;
    }
    commit_nested(state, tree, ctx, site, anchors.xo_pos, xo_prod_box, xo_prod_box);
    return true;
}

// 3. Scanline sliding-ring (`store_at(par).compute_at(yi)`) or zero-overlap 1-row `compute_at(yi)`
//    placement within the current root host's L1/L2 segment budgets.
bool try_place_cpu_sliding_ring(PlacementState &state,
                                ScheduleTree &tree,
                                const PlacementContext &ctx,
                                const LatticeSite &site,
                                const CPUAnchorScopes &anchors,
                                const CPULatticeMetrics &m,
                                bool want_sliding) {
    if (!want_sliding || anchors.yi_pos <= anchors.par_pos || m.non_monotonic) {
        return false;
    }

    const FuncNode &node = ctx.dag.nodes[site.idx];
    const bool has_vertical_overlap =
        (m.can_slide_func && m.yi_prod_box.size() >= 2 &&
         (m.yi_prod_box[1] >= 2 || m.max_span_y >= 2));
    const uint64_t eff_yi_l2_bytes = has_vertical_overlap ? m.ring_bytes : m.yi_row_bytes;
    const uint64_t eff_yi_l1_bytes = has_vertical_overlap ? m.steady_ring_l1_bytes : m.yi_row_bytes;
    const bool zero_halo_multistage_stack =
        (m.zero_spatial_halo && num_func_stages(node) >= 4 && site.read_sites.size() == 1 &&
         !any_outgoing_edge_has_gather(ctx.dag, node) && m.yi_row_bytes <= state.budgets.stack_budget);
    const bool sliding_fits_segment =
        ((eff_yi_l2_bytes < site.outer_box_bytes || zero_halo_multistage_stack) &&
         state.active_l2_per_root[site.common_root_host] + eff_yi_l2_bytes <= state.budgets.l2_budget &&
         (state.active_sliding_l1_per_root[site.common_root_host] == 0 ||
          state.active_sliding_l1_per_root[site.common_root_host] + eff_yi_l1_bytes <=
              state.budgets.sliding_l1_segment_budget));
    if (!sliding_fits_segment) {
        return false;
    }

    FuncScheduleSpec &spec = tree.funcs[site.idx];
    const std::string &anchor_func = site.lcp[anchors.par_pos].func_name;
    if (!has_vertical_overlap) {
        // Law 4 (Ring Overlap Law): with zero row overlap, Halide's `SlidingWindow` is a no-op,
        // so `compute_at(yi)` allocates one L1-resident scanline instead of `tile_y` rows.
        spec.placement = PlacementKind::ComputeAt;
        spec.compute_at_func = anchor_func;
        spec.compute_at_var = site.lcp[anchors.yi_pos].var_name;
        if (m.yi_row_bytes <= state.budgets.stack_budget) {
            spec.memory_type = MemoryType::Stack;
        } else {
            spec.memory_type = MemoryType::Auto;
            spec.hoist_storage = true;
        }
    } else {
        spec.placement = PlacementKind::StoreAtComputeAt;
        spec.store_at_func = anchor_func;
        spec.store_at_var = site.lcp[anchors.par_pos].var_name;
        spec.compute_at_func = anchor_func;
        spec.compute_at_var = site.lcp[anchors.yi_pos].var_name;
        spec.hoist_storage = true;
    }

    try_fold_sliding_storage(spec, ctx, site, m.can_slide_func, m.yi_prod_box, m.max_span_y);

    state.active_l2_per_root[site.common_root_host] += eff_yi_l2_bytes;
    state.active_sliding_l1_per_root[site.common_root_host] += eff_yi_l1_bytes;
    commit_nested(state, tree, ctx, site, anchors.yi_pos, m.yi_prod_box, m.yi_prod_box);
    return true;
}

// 4. Outer parallel-tile placement (`compute_at(anchor, par)`) when the full tile fits in L2.
bool try_place_cpu_outer_tile(PlacementState &state,
                              ScheduleTree &tree,
                              const PlacementContext &ctx,
                              const LatticeSite &site,
                              const CPUAnchorScopes &anchors,
                              const CPULatticeMetrics &m,
                              bool want_sliding) {
    const bool tile_fits_segment =
        (state.active_l2_per_root[site.common_root_host] + site.outer_box_bytes <= state.budgets.l2_budget &&
         (!want_sliding || state.active_sliding_l1_per_root[site.common_root_host] == 0));
    if (m.coarse_recompute_excess || !tile_fits_segment || site.outer_box_bytes > m.root_bytes_u64) {
        return false;
    }

    FuncScheduleSpec &spec = tree.funcs[site.idx];
    spec.placement = PlacementKind::ComputeAt;
    spec.compute_at_func = site.lcp[anchors.par_pos].func_name;
    spec.compute_at_var = site.lcp[anchors.par_pos].var_name;
    spec.memory_type = MemoryType::Auto;
    if (site.outer_box_bytes > state.budgets.stack_budget) {
        spec.hoist_storage = true;
    }
    state.active_l2_per_root[site.common_root_host] += site.outer_box_bytes;
    commit_nested(state, tree, ctx, site, anchors.par_pos, site.prop_outer_box, site.prop_outer_box);
    return true;
}

}  // namespace

// Places producer `site.idx` along the CPU dominance lattice:
//   0. Footprint-invariance hoist to `ComputeRoot`
//   1. Update-stage `RVar` slice fusion
//   2. Inner X-subtile `ComputeAt(xo)`
//   3. Scanline `SlidingRing` / 1-row `ComputeAt(yi)`
//   4. Outer parallel-tile `ComputeAt(par)`
//   5. `ComputeRoot` checkpoint fallback
void place_producer_on_cpu_lattice(PlacementState &state,
                                   ScheduleTree &tree,
                                   const PlacementContext &ctx,
                                   const LatticeSite &site,
                                   int64_t alu_ops) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    const CPUAnchorScopes anchors = find_cpu_anchor_scopes(site.lcp, node);

    uint64_t n_host_tasks = 1ULL;
    if (should_hoist_invariant_producer_to_root(
            state, ctx.dag, node, site.common_root_host, site.outer_box_bytes,
            nullptr, /*is_gpu=*/false, &n_host_tasks)) {
        place_at_root(state, tree, ctx, site.idx);
        return;
    }

    if (try_place_cpu_rvar_slice(state, tree, ctx, site, anchors.par_pos)) {
        return;
    }

    const CPULatticeMetrics m = compute_cpu_lattice_metrics(state, ctx, site, anchors, alu_ops, n_host_tasks);

    if (try_place_cpu_inner_xo(state, tree, ctx, site, anchors, m)) {
        return;
    }

    const bool can_scanline_yi =
        (anchors.yi_pos > anchors.par_pos && (m.can_slide_func || (m.can_subtile_func && m.max_span_y == 1)));
    const bool want_sliding =
        (!m.coarse_recompute_excess && can_scanline_yi &&
         (state.lattice_level == DominanceLatticeLevel::SlidingRing ||
          state.lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt ||
          m.prefer_scanline_for_rvar_control));

    if (try_place_cpu_sliding_ring(state, tree, ctx, site, anchors, m, want_sliding)) {
        return;
    }

    if (try_place_cpu_outer_tile(state, tree, ctx, site, anchors, m, want_sliding)) {
        return;
    }

    // L1/L2 segment capacity saturated: checkpoint at `ComputeRoot` to start a fresh upstream segment.
    place_at_root(state, tree, ctx, site.idx);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
