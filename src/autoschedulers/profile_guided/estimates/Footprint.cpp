// Footprint estimation model: per-Func tile/halo propagation, sliding-window ring buffers,
// parallel trip counts, and recompute multipliers across a subgraph.

#include "estimates/Footprint.h"

#include "analysis/Dataflow.h"
#include "schedule/Simulation.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

// Halide's StorageFolding never folds a line buffer to more rows than this.
constexpr uint64_t kMaxAutoFoldRows = 256;

// Producers with 2..4 channels are recomputed per channel when the channel loop is outside them.
constexpr uint64_t kMaxRecomputedChannels = 4;

bool is_root_sentinel(const std::string &var_name) {
    return var_name == "root" || var_name == "__root";
}

// Returns true if an outer X-tile loop sits at or outside `store_at_var` in `host_spec`,
// bounding a producer ring buffer's X width to `host_tx` (+ halo) rather than full width `W`.
bool is_x_tiled_outside_store_var(const FuncNode &host_node,
                                  const FuncScheduleSpec &host_spec,
                                  const std::string &store_at_var,
                                  uint64_t host_tx,
                                  int natural_lanes) {
    const uint64_t host_w = dim_extent_u64(host_node, 0);
    if (host_tx >= host_w || store_at_var.empty() || is_root_sentinel(store_at_var)) {
        return false;
    }

    if (!host_spec.stages.empty() && !host_spec.stages[0].reorder_vars.empty()) {
        const auto &rv = host_spec.stages[0].reorder_vars;  // Innermost to outermost
        int store_pos = -1;
        for (size_t i = 0; i < rv.size(); ++i) {
            if (rv[i] == store_at_var) {
                store_pos = static_cast<int>(i);
                break;
            }
        }

        std::unordered_set<std::string> x_outer_vars;
        const std::string x_dim = !host_node.root_bounds.empty() ? host_node.root_bounds[0].var : "x";
        for (const auto &sp : host_spec.stages[0].splits) {
            if (!sp.is_rvar && (sp.old_var == x_dim || x_outer_vars.count(sp.old_var))) {
                x_outer_vars.insert(sp.outer_var);
            }
        }
        for (const auto &fu : host_spec.stages[0].fuses) {
            if (x_outer_vars.count(fu.var1) || x_outer_vars.count(fu.var2)) {
                x_outer_vars.insert(fu.fused_var);
            }
        }

        if (store_pos >= 0 && !x_outer_vars.empty()) {
            for (size_t i = static_cast<size_t>(store_pos); i < rv.size(); ++i) {
                if (x_outer_vars.count(rv[i])) {
                    return true;
                }
            }
            return false;
        }
    }

    if (store_at_var.find("xo") != std::string::npos ||
        store_at_var.find("tile") != std::string::npos ||
        store_at_var.find("bx") != std::string::npos) {
        return true;
    }
    return host_tx > static_cast<uint64_t>((std::max)(1, natural_lanes * 2));
}

struct PropagatedTileBox {
    uint64_t nx = 1;
    uint64_t ny = 1;
    std::vector<int64_t> full_box;
};

// Computes the required producer box `(nx, ny, full_box)` in `prod_node` to evaluate `cons_box`
// in `cons_node` (with optional `fixed_rvar_extents` when attached inside a consumer `RVar` loop).
PropagatedTileBox propagate_tile_across_edge(const FuncGraphInfo &dag,
                                             uint64_t cons_tx,
                                             uint64_t cons_ty,
                                             const std::vector<int64_t> *cons_full_box,
                                             const std::map<std::string, int64_t> *fixed_rvar_extents,
                                             const FuncNode &cons_node,
                                             const FuncNode &prod_node,
                                             const EdgeSpanInfo &edge) {
    PropagatedTileBox out;
    const uint64_t w_p = dim_extent_u64(prod_node, 0);
    const uint64_t h_p = dim_extent_u64(prod_node, 1);
    out.full_box.resize(prod_node.root_bounds.size(), 1);
    for (size_t d = 0; d < prod_node.root_bounds.size(); ++d) {
        out.full_box[d] = (std::max)(int64_t{1}, prod_node.root_bounds[d].extent_est);
    }
    if (!cons_node.stages.empty() && !prod_node.root_bounds.empty()) {
        std::vector<int64_t> cons_box(cons_node.root_bounds.size(), 1);
        for (size_t d = 0; d < cons_node.root_bounds.size(); ++d) {
            cons_box[d] = (cons_full_box != nullptr && d < cons_full_box->size() && (*cons_full_box)[d] > 0) ?
                              (*cons_full_box)[d] :
                              (std::max)(int64_t{1}, cons_node.root_bounds[d].extent_est);
        }
        if (!cons_box.empty()) {
            cons_box[0] = static_cast<int64_t>((std::min)(dim_extent_u64(cons_node, 0), (std::max)(uint64_t{1}, cons_tx)));
        }
        if (cons_box.size() >= 2) {
            cons_box[1] = static_cast<int64_t>((std::min)(dim_extent_u64(cons_node, 1), (std::max)(uint64_t{1}, cons_ty)));
        }
        bool direct_matched = false;
        std::vector<int64_t> p_box = compute_direct_producer_box_extents(
            dag, prod_node, cons_node, cons_box, fixed_rvar_extents, &direct_matched);
        if (!direct_matched) {
            p_box = compute_exact_producer_box_extents(
                dag, prod_node, cons_node, cons_box, fixed_rvar_extents);
        }
        out.nx = !p_box.empty() ? (std::min)(w_p, static_cast<uint64_t>((std::max)(int64_t{1}, p_box[0]))) : 1ULL;
        out.ny = p_box.size() >= 2 ? (std::min)(h_p, static_cast<uint64_t>((std::max)(int64_t{1}, p_box[1]))) : 1ULL;
        out.full_box = p_box;
        return out;
    }

    if (edge.has_gather) {
        out.nx = w_p;
        out.ny = h_p;
        return out;
    }

    uint64_t need_x = cons_tx;
    uint64_t need_y = cons_ty;
    if (edge.is_downsample && edge.decim > 1) {
        need_x = saturating_mul_u64(cons_tx, edge.decim);
        need_y = saturating_mul_u64(cons_ty, edge.decim);
    } else if (edge.is_upsample && edge.decim > 1) {
        need_x = ceil_div_u64(cons_tx, edge.decim);
        need_y = ceil_div_u64(cons_ty, edge.decim);
    }

    need_x = (std::min)(w_p, saturating_add_u64(need_x, edge.span_x - 1));
    need_y = (std::min)(h_p, saturating_add_u64(need_y, edge.span_y - 1));
    out.nx = (std::max)(uint64_t{1}, need_x);
    out.ny = (std::max)(uint64_t{1}, need_y);
    if (!out.full_box.empty()) {
        out.full_box[0] = static_cast<int64_t>(out.nx);
    }
    if (out.full_box.size() >= 2) {
        out.full_box[1] = static_cast<int64_t>(out.ny);
    }
    return out;
}

// Computes how many times a lower-dimensional producer (e.g., 2D luminance) is redundantly
// evaluated across a 3D consumer's channel axis when the channel loop sits at or outside
// `anchor_var`. Pure function.
double compute_outer_channel_recompute(const FuncNode &host_node,
                                       const FuncScheduleSpec &host_spec,
                                       const std::string &anchor_var) {
    if (host_node.root_bounds.size() < 3 || host_spec.stages.empty()) {
        return 1.0;
    }
    const uint64_t c_ext = dim_extent_u64(host_node, 2);
    if (c_ext < 2 || c_ext > kMaxRecomputedChannels) {
        return 1.0;
    }
    const std::string &c_var = host_node.root_bounds[2].var;
    const StageScheduleSpec &s0 = host_spec.stages[0];

    std::unordered_map<std::string, uint64_t> c_factor_in_var;
    c_factor_in_var[c_var] = c_ext;
    for (const auto &sp : s0.splits) {
        const auto it = c_factor_in_var.find(sp.old_var);
        if (it != c_factor_in_var.end()) {
            const uint64_t parent = it->second;
            const uint64_t f = static_cast<uint64_t>(effective_split_factor_est(
                sp, static_cast<int64_t>((std::min<uint64_t>)(parent, uint64_t{1} << 60))));
            c_factor_in_var.erase(it);
            c_factor_in_var[sp.inner_var] = (std::min)(parent, f);
            c_factor_in_var[sp.outer_var] = ceil_div_u64(parent, f);
        }
    }
    for (const auto &fu : s0.fuses) {
        const uint64_t f1 = c_factor_in_var.count(fu.var1) ? c_factor_in_var[fu.var1] : 1ULL;
        const uint64_t f2 = c_factor_in_var.count(fu.var2) ? c_factor_in_var[fu.var2] : 1ULL;
        if (f1 > 1 || f2 > 1) {
            // Preserve pre-fuse `var1`/`var2` entries because `s0.reorder_vars` uses pre-fuse names.
            c_factor_in_var[fu.fused_var] = saturating_mul_u64(f1, f2);
        }
    }

    const auto &rv = s0.reorder_vars;
    int anchor_pos = -1;
    for (size_t i = 0; i < rv.size(); ++i) {
        if (rv[i] == anchor_var) {
            anchor_pos = static_cast<int>(i);
            break;
        }
    }
    if (anchor_pos < 0) {
        return 1.0;
    }

    uint64_t prod = 1ULL;
    for (size_t i = static_cast<size_t>(anchor_pos); i < rv.size(); ++i) {
        const auto cit = c_factor_in_var.find(rv[i]);
        if (cit != c_factor_in_var.end() && cit->second > 1) {
            prod = saturating_mul_u64(prod, cit->second);
        }
    }
    return static_cast<double>((std::max)(uint64_t{1}, prod));
}

struct ConsumerTileDemand {
    uint64_t req_tx = 1;
    uint64_t req_ty = 1;
    std::vector<int64_t> req_box;
    uint64_t max_span_y = 1;
    double inline_rho_sum = 1.0;
};

// Extracts active RVar step extents via `ScheduleState::compute_loop_footprint`.
std::map<std::string, int64_t> extract_fixed_rvars_for_consumer(const FuncNode &cons_node,
                                                                const FuncScheduleSpec *cons_spec,
                                                                const FuncScheduleSpec *prod_spec) {
    if (!cons_spec || !prod_spec || prod_spec->placement != PlacementKind::ComputeAt ||
        prod_spec->compute_at_func != cons_node.name || prod_spec->compute_at_var.empty()) {
        return {};
    }
    for (const StageScheduleSpec &cst : cons_spec->stages) {
        if (auto fp = compute_loop_footprint(cons_node, nullptr, cst, prod_spec->compute_at_var)) {
            return fp->rvar_slices;
        }
    }
    return {};
}

// Aggregates required producer box dimensions `(req_tx, req_ty, req_box)`, vertical stencil span,
// and inlined recompute factor across all subgraph consumers of `node`. Pure function.
ConsumerTileDemand accumulate_consumer_tile_demands(const FuncNode &node,
                                                    const FuncScheduleSpec *prod_spec,
                                                    const PerFuncFootprint &fp,
                                                    const ScheduleTree &candidate,
                                                    const FuncGraphInfo &dag,
                                                    const std::unordered_set<int> &sg_set,
                                                    const SubgraphFootprintPlan &plan) {
    const uint64_t w = dim_extent_u64(node, 0);
    const uint64_t h = dim_extent_u64(node, 1);

    uint64_t max_need_x = 0;
    uint64_t max_need_y = 0;
    std::vector<int64_t> max_box(node.root_bounds.size(), 1);
    uint64_t max_span_y = 1;
    double inline_rho_sum = 0.0;
    int matched_consumers = 0;

    for (const std::string &cons_name : node.consumers) {
        const auto cit = dag.name_to_index.find(cons_name);
        if (cit == dag.name_to_index.end() || !sg_set.count(cit->second)) {
            continue;
        }
        const int c_idx = cit->second;
        const FuncNode &cons_node = dag.nodes[c_idx];
        const FuncScheduleSpec *cons_spec = find_spec(candidate, cons_node);
        const PerFuncFootprint &cons_fp = plan.by_func.at(c_idx);
        const EdgeSpanInfo edge = summarize_edge(node, cons_node);
        const std::map<std::string, int64_t> fixed_rv =
            extract_fixed_rvars_for_consumer(cons_node, cons_spec, prod_spec);

        max_span_y = (std::max)(max_span_y, edge.span_y);
        const uint64_t base_cx = cons_fp.req_tx > 0 ? cons_fp.req_tx : cons_fp.tile_x;
        const uint64_t base_cy = cons_fp.req_ty > 0 ? cons_fp.req_ty : cons_fp.tile_y;
        const PropagatedTileBox pbox = propagate_tile_across_edge(
            dag, base_cx, base_cy,
            cons_fp.req_box.empty() ? nullptr : &cons_fp.req_box,
            fixed_rv.empty() ? nullptr : &fixed_rv,
            cons_node, node, edge);
        max_need_x = (std::max)(max_need_x, pbox.nx);
        max_need_y = (std::max)(max_need_y, pbox.ny);
        for (size_t d = 0; d < max_box.size() && d < pbox.full_box.size(); ++d) {
            max_box[d] = (std::max)(max_box[d], pbox.full_box[d]);
        }

        double taps = 1.0;
        if (!edge.is_pointwise) {
            const double span_taps = edge.is_separable ?
                                         static_cast<double>(edge.span_x + edge.span_y - 1) :
                                         static_cast<double>(saturating_mul_u64(edge.span_x, edge.span_y));
            uint64_t max_rdom_pts = 1ULL;
            for (const EdgeFootprint &ef : cons_node.incoming_edges) {
                if (ef.producer_name != node.name || ef.consumer_stage < 0) {
                    continue;
                }
                const StageAnalysis *cons_sa = find_stage_analysis(cons_node, ef.consumer_stage);
                if (cons_sa == nullptr) {
                    continue;
                }
                uint64_t rpts = 1ULL;
                for (const DimBound &rv : cons_sa->rvars) {
                    rpts = saturating_mul_u64(rpts, static_cast<uint64_t>((std::max<int64_t>)(1, rv.extent_est)));
                }
                max_rdom_pts = (std::max)(max_rdom_pts, rpts);
            }
            const double max_eval_taps = static_cast<double>(
                saturating_mul_u64((std::max)(uint64_t{1}, edge.call_site_count), max_rdom_pts));
            taps = (std::min)(span_taps, max_eval_taps);
        }
        const double pts_ratio =
            static_cast<double>(estimated_root_points_u64(cons_node)) /
            static_cast<double>((std::max)(uint64_t{1}, estimated_root_points_u64(node)));
        // A 1-tap coordinate interleave (`select(x % 2 == 0, a(x/2, y), b(x/2, y))`) or a 2D->3D
        // channel `mux(c, {r, g, b})` evaluates each branch on only a partition of the consumer's
        // domain, so each producer point is evaluated once rather than `pts_ratio` times.
        bool is_1tap_interleave = false;
        if (edge.call_site_count == 1 && edge.span_x <= 1 && edge.span_y <= 1) {
            for (const EdgeFootprint &ef : cons_node.incoming_edges) {
                if (ef.producer_name == node.name && ef.is_upsample) {
                    is_1tap_interleave = true;
                    break;
                }
            }
        }
        const bool is_channel_mux_branch =
            (edge.call_site_count == 1 && edge.span_x <= 1 && edge.span_y <= 1 &&
             node.root_bounds.size() == 2 && cons_node.root_bounds.size() == 3 &&
             cons_node.producers.size() >= 2 &&
             dim_extent_u64(cons_node, 0) == w && dim_extent_u64(cons_node, 1) == h);
        const double eff_pts_ratio = (is_1tap_interleave || is_channel_mux_branch) ? 1.0 : pts_ratio;
        inline_rho_sum += cons_fp.recompute_rho * taps * eff_pts_ratio;
        ++matched_consumers;
    }

    if (matched_consumers == 0) {
        uint64_t host_tx = fp.tile_x;
        uint64_t host_ty = fp.tile_y;
        if (fp.root_host_idx >= 0 && static_cast<size_t>(fp.root_host_idx) < dag.nodes.size()) {
            const FuncNode &hnode = dag.nodes[fp.root_host_idx];
            if (const FuncScheduleSpec *hspec = find_spec(candidate, hnode)) {
                const auto [htx, hty] = infer_tile_xy(hnode, *hspec);
                host_tx = (std::max)(host_tx, htx);
                host_ty = (std::max)(host_ty, hty);
            }
        }
        max_need_x = (std::min)(w, host_tx);
        max_need_y = (std::min)(h, host_ty);
        for (size_t d = 0; d < max_box.size(); ++d) {
            max_box[d] = (std::max)(int64_t{1}, node.root_bounds[d].extent_est);
        }
        inline_rho_sum = 1.0;
    }

    ConsumerTileDemand demand;
    demand.req_tx = (std::max)(uint64_t{1}, (std::min)(w, max_need_x));
    demand.req_ty = (std::max)(uint64_t{1}, (std::min)(h, max_need_y));
    if (!max_box.empty()) {
        max_box[0] = static_cast<int64_t>(demand.req_tx);
    }
    if (max_box.size() >= 2) {
        max_box[1] = static_cast<int64_t>(demand.req_ty);
    }
    demand.req_box = std::move(max_box);
    demand.max_span_y = max_span_y;
    demand.inline_rho_sum = inline_rho_sum;
    return demand;
}

struct HostTileAnchor {
    const FuncNode *node = nullptr;
    const FuncScheduleSpec *spec = nullptr;
    const PerFuncFootprint *fp = nullptr;
    double rho = 1.0;
    uint64_t tx = 1;
    uint64_t ty = 1;
};

// Resolves the enclosing root host Func, schedule spec, tile dimensions, and recompute factor
// for a nested `ComputeAt` or `StoreAtComputeAt` producer `fp`. Pure function.
HostTileAnchor resolve_host_tile_anchor(const PerFuncFootprint &fp,
                                        const ScheduleTree &candidate,
                                        const FuncGraphInfo &dag,
                                        const SubgraphFootprintPlan &plan) {
    HostTileAnchor anchor;
    anchor.tx = fp.tile_x;
    anchor.ty = fp.tile_y;
    if (fp.root_host_idx < 0 || static_cast<size_t>(fp.root_host_idx) >= dag.nodes.size()) {
        return anchor;
    }
    anchor.node = &dag.nodes[fp.root_host_idx];
    anchor.spec = find_spec(candidate, *anchor.node);
    const auto hit = plan.by_func.find(fp.root_host_idx);
    if (hit != plan.by_func.end()) {
        anchor.fp = &hit->second;
        anchor.rho = hit->second.recompute_rho;
        anchor.tx = hit->second.tile_x;
        anchor.ty = hit->second.tile_y;
    } else if (anchor.spec) {
        const auto [htx, hty] = infer_tile_xy(*anchor.node, *anchor.spec);
        anchor.tx = htx;
        anchor.ty = hty;
    }
    return anchor;
}

bool host_extra_dim_at_or_outside_anchor(const FuncNode &host_node,
                                         const FuncScheduleSpec &host_spec,
                                         size_t d,
                                         const std::string &anchor_var) {
    if (d >= host_node.root_bounds.size()) {
        return false;
    }
    const std::string &hd_var = host_node.root_bounds[d].var;
    if (hd_var == anchor_var || is_channel_hoisted_outside_spatial_tile(host_node, host_spec, hd_var)) {
        return true;
    }
    if (!host_spec.stages.empty()) {
        for (const auto &fu : host_spec.stages[0].fuses) {
            if (fu.fused_var == anchor_var && (fu.var1 == hd_var || fu.var2 == hd_var)) {
                return true;
            }
        }
    }
    return false;
}

// Recompute multiplier when a producer must compute multiple slices along an extra dim `d >= 2`
// (e.g. a downstream reduction over all `z` disparities) inside a host loop that iterates over `d`
// one slice at a time (`host.req_box[d] == 1 && fp.req_box[d] > 1`).
double compute_reduction_over_outer_extra_dim_recompute(const FuncNode &node,
                                                        const PerFuncFootprint &fp,
                                                        const HostTileAnchor &host,
                                                        const std::string &anchor_var) {
    if (!host.node || !host.spec || !host.fp || anchor_var.empty() || is_root_sentinel(anchor_var)) {
        return 1.0;
    }
    const size_t n_extra = (std::min)((std::min)(node.root_bounds.size(), host.node->root_bounds.size()),
                                      (std::min)(fp.req_box.size(), host.fp->req_box.size()));
    double factor = 1.0;
    for (size_t d = 2; d < n_extra; ++d) {
        const bool host_sliced_d =
            (host.fp->req_box[d] == 1 || host.node->root_bounds[d].var == anchor_var);
        if (host_sliced_d && fp.req_box[d] > 1 &&
            host_extra_dim_at_or_outside_anchor(*host.node, *host.spec, d, anchor_var)) {
            const uint64_t h_ext = dim_extent_u64(*host.node, d);
            const uint64_t req_d = static_cast<uint64_t>(fp.req_box[d]);
            factor *= static_cast<double>((std::max)(uint64_t{1}, (std::min)(h_ext, req_d)));
        }
    }
    return factor;
}

// Computes the non-spatial extra-dimension extent (`d >= 2`) simultaneously live inside
// `alloc_anchor_var`, dividing out channel extent when hoisted outside the spatial tile.
uint64_t effective_unhoisted_extra_extent(const FuncNode &node,
                                          const PerFuncFootprint &fp,
                                          const HostTileAnchor &host,
                                          const std::string &alloc_anchor_var) {
    uint64_t eff_extra_ext = extra_dims_extent_u64(node);
    if (fp.req_box.size() >= 3) {
        uint64_t sliced_prod = 1ULL;
        for (size_t d = 2; d < fp.req_box.size(); ++d) {
            sliced_prod = saturating_mul_u64(
                sliced_prod, static_cast<uint64_t>((std::max)(int64_t{1}, fp.req_box[d])));
        }
        eff_extra_ext = (std::min)(eff_extra_ext, sliced_prod);
    }
    if (!host.node || !host.spec || node.root_bounds.size() < 3 ||
        host.node->root_bounds.size() < 3 || alloc_anchor_var.empty() ||
        is_root_sentinel(alloc_anchor_var)) {
        return eff_extra_ext;
    }
    for (size_t d = 2; d < (std::min)(node.root_bounds.size(), host.node->root_bounds.size()); ++d) {
        const bool host_sliced_d =
            (host.fp && d < host.fp->req_box.size() && host.fp->req_box[d] == 1) ||
            host.node->root_bounds[d].var == alloc_anchor_var;
        if (host_sliced_d && d < fp.req_box.size() && fp.req_box[d] > 1) {
            // Consumer reduces across `d` inside a single-slice outer loop: all `req_box[d]` slices
            // remain live inside `alloc_anchor_var`.
            continue;
        }
        const bool hd_at_or_outside_anchor =
            host_extra_dim_at_or_outside_anchor(*host.node, *host.spec, d, alloc_anchor_var);
        if (hd_at_or_outside_anchor && dim_extent_u64(node, d) == dim_extent_u64(*host.node, d)) {
            eff_extra_ext = (std::max)(uint64_t{1},
                                       eff_extra_ext / (std::max)(uint64_t{1}, dim_extent_u64(node, d)));
        }
    }
    return eff_extra_ext;
}

// Populates `alloc_bytes`, `active_l1_bytes`, and `recompute_rho` on `fp` for a
// `StoreAtComputeAt` sliding-window producer, accounting for automatic power-of-two storage
// folding and scanline vs X-tiled ring buffers.
void populate_sliding_window_footprint(const FuncNode &node,
                                       const FuncScheduleSpec &spec,
                                       const HostTileAnchor &host,
                                       uint64_t eff_extra_ext,
                                       double overlap_x,
                                       double overlap_y,
                                       bool non_monotonic,
                                       int nat_lanes,
                                       PerFuncFootprint &fp) {
    const uint64_t w = dim_extent_u64(node, 0);
    const uint64_t h = dim_extent_u64(node, 1);
    const uint64_t bpp = bytes_per_point_u64(node);

    // Sliding window reuses rows within each strip, paying cold-start apron only once per outer
    // `store_at` strip (`1.0` if `store_root`).
    if (!non_monotonic && is_root_sentinel(spec.store_at_var)) {
        overlap_y = 1.0;
    }

    double eff_overlap_x = overlap_x;
    uint64_t alloc_x = fp.req_tx;
    if (host.node && host.spec &&
        !is_x_tiled_outside_store_var(*host.node, *host.spec, spec.store_at_var, host.tx, nat_lanes)) {
        alloc_x = w;
        eff_overlap_x = 1.0;  // Full-scanline ring buffer incurs zero X tile-seam recompute.
    }
    if (spec.align_modulus > 1) {
        alloc_x = align_up_u64(alloc_x, static_cast<uint64_t>(spec.align_modulus));
    }

    uint64_t alloc_y = fp.req_ty;
    if (spec.fold_storage.has_value() && spec.fold_storage->factor > 0) {
        alloc_y = (std::min)(alloc_y, static_cast<uint64_t>(spec.fold_storage->factor));
    } else if (is_root_sentinel(spec.store_at_var)) {
        alloc_y = h;
    } else if (!non_monotonic) {
        // Halide's StorageFolding pass folds monotonic line buffers to `next_pow2(warmup_rows)`,
        // where `warmup_rows = 1 + cumulative_halo_y`.
        const uint64_t base_y = (std::max)(uint64_t{1}, (std::min)(h, host.ty));
        const uint64_t cum_halo_y = fp.req_ty > base_y ? (fp.req_ty - base_y) : 0ULL;
        const uint64_t warmup_rows =
            (std::max)(uint64_t{2}, (std::max)(uint64_t{1} + cum_halo_y, fp.max_cons_span_y + uint64_t{1}));
        uint64_t auto_fold_rows = 1ULL;
        while (auto_fold_rows < warmup_rows && auto_fold_rows < kMaxAutoFoldRows) {
            auto_fold_rows <<= 1;
        }
        alloc_y = (std::min)(alloc_y, auto_fold_rows);
    }

    double channel_recompute = 1.0;
    if (host.node && host.spec && host.node->root_bounds.size() >= 3 &&
        node.root_bounds.size() < host.node->root_bounds.size()) {
        channel_recompute = compute_outer_channel_recompute(*host.node, *host.spec, spec.compute_at_var);
    }
    channel_recompute *=
        compute_reduction_over_outer_extra_dim_recompute(node, fp, host, spec.compute_at_var);

    const uint64_t row_bytes = saturating_mul_u64(saturating_mul_u64(alloc_x, eff_extra_ext), bpp);
    fp.alloc_bytes = saturating_mul_u64(row_bytes, (std::max)(uint64_t{1}, alloc_y));

    const uint64_t active_rows =
        (std::min)((std::max)(uint64_t{1}, alloc_y), (std::max)(uint64_t{1}, fp.max_cons_span_y));
    const uint64_t active_x = spec.align_modulus > 1 ?
                                  align_up_u64(fp.req_tx, static_cast<uint64_t>(spec.align_modulus)) :
                                  fp.req_tx;
    fp.active_l1_bytes = saturating_mul_u64(
        saturating_mul_u64(saturating_mul_u64(active_x, active_rows), eff_extra_ext), bpp);
    fp.recompute_rho = (std::max)(1.0, host.rho * eff_overlap_x * overlap_y * channel_recompute);
}

// Populates `alloc_bytes`, `active_l1_bytes`, and `recompute_rho` on `fp` for a `ComputeAt`
// tile/strip producer, distinguishing inner `Stack`/`xo` subtiles from outer L2 tiles.
void populate_compute_at_footprint(const FuncNode &node,
                                   const FuncScheduleSpec &spec,
                                   const HostTileAnchor &host,
                                   uint64_t eff_extra_ext,
                                   double overlap_x,
                                   double overlap_y,
                                   int nat_lanes,
                                   PerFuncFootprint &fp) {
    const uint64_t bpp = bytes_per_point_u64(node);

    double eff_overlap_x = overlap_x;
    if (host.node && host.spec &&
        !is_x_tiled_outside_store_var(*host.node, *host.spec, spec.compute_at_var, host.tx, nat_lanes)) {
        eff_overlap_x = 1.0;
    }

    double channel_recompute = 1.0;
    if (host.node && host.spec && host.node->root_bounds.size() >= 3 &&
        node.root_bounds.size() < host.node->root_bounds.size()) {
        channel_recompute = compute_outer_channel_recompute(*host.node, *host.spec, spec.compute_at_var);
    }
    channel_recompute *=
        compute_reduction_over_outer_extra_dim_recompute(node, fp, host, spec.compute_at_var);

    uint64_t alloc_x = fp.req_tx;
    uint64_t alloc_y = fp.req_ty;
    if (!spec.bound_extents.empty()) {
        const std::vector<std::string> pargs = get_pure_storage_args(node);
        uint64_t bound_extra = 1ULL;
        bool has_bound_extra = false;
        for (size_t d = 0; d < pargs.size(); ++d) {
            uint64_t d_ext = dim_extent_u64(node, d);
            for (const BoundExtentSpec &be : spec.bound_extents) {
                if (be.dim_var == pargs[d] && be.extent > 0) {
                    d_ext = (std::min)(d_ext, static_cast<uint64_t>(be.extent));
                    if (d >= 2) {
                        has_bound_extra = true;
                    }
                    break;
                }
            }
            if (d == 0) {
                alloc_x = (std::min)(alloc_x, d_ext);
            } else if (d == 1) {
                alloc_y = (std::min)(alloc_y, d_ext);
            } else {
                bound_extra = saturating_mul_u64(bound_extra, d_ext);
            }
        }
        if (has_bound_extra) {
            eff_extra_ext = (std::min)(eff_extra_ext, bound_extra);
        }
    }
    if (spec.align_modulus > 1) {
        alloc_x = align_up_u64(alloc_x, static_cast<uint64_t>(spec.align_modulus));
    }
    if (spec.fold_storage.has_value() && spec.fold_storage->factor > 0) {
        alloc_y = (std::min)(alloc_y, static_cast<uint64_t>(spec.fold_storage->factor));
    }

    fp.alloc_bytes = saturating_mul_u64(
        saturating_mul_u64(saturating_mul_u64(alloc_x, alloc_y), eff_extra_ext), bpp);
    if (!node.is_output) {
        fp.alloc_bytes = (std::min)(fp.alloc_bytes,
                                    saturating_mul_u64(estimated_root_bytes_u64(node), 2ULL));
    }

    const bool inner_subtile_site =
        (spec.memory_type == MemoryType::Stack ||
         spec.compute_at_var.find("xo") != std::string::npos);
    double eff_overlap_y = overlap_y;
    if (inner_subtile_site) {
        fp.active_l1_bytes = fp.alloc_bytes;
    } else {
        const uint64_t active_rows =
            (std::min)((std::max)(uint64_t{1}, alloc_y), (std::max)(uint64_t{1}, fp.max_cons_span_y));
        fp.active_l1_bytes = saturating_mul_u64(
            saturating_mul_u64(saturating_mul_u64(alloc_x, active_rows), eff_extra_ext), bpp);
        // Model cold-start `SlidingWindow` ring warm-up rows (`~0.5 * (alloc_y - active_rows)`)
        // recomputed once per task height `host.ty` so taller tiles (`tile_y >= 256`) properly
        // beat short tiles (`tile_y <= 120`) on deep stencil chains and upsample pyramids.
        if (spec.placement == PlacementKind::StoreAtComputeAt && host.ty > 1 && alloc_y > active_rows) {
            const double warmup_rows = 0.5 * static_cast<double>(alloc_y - active_rows);
            eff_overlap_y *= (1.0 + warmup_rows / static_cast<double>(host.ty));
        }
    }
    fp.recompute_rho = (std::max)(1.0, host.rho * eff_overlap_x * eff_overlap_y * channel_recompute);
}

}  // namespace

Type primary_type(const FuncNode &node) {
    if (!node.output_types.empty()) {
        return node.output_types[0];
    }
    const int elem_bits =
        (std::max)(1, node.bytes_per_point / (std::max)(1, node.num_tuple_elements)) * 8;
    if (elem_bits == 8 || elem_bits == 16 || elem_bits == 64) {
        return UInt(elem_bits);
    }
    return Float(32);
}

uint64_t bytes_per_point_u64(const FuncNode &node) {
    if (node.bytes_per_point > 0) {
        return static_cast<uint64_t>(node.bytes_per_point);
    }
    if (!node.output_types.empty()) {
        uint64_t sum = 0;
        for (const Type &t : node.output_types) {
            sum += static_cast<uint64_t>((std::max)(1, t.bytes()));
        }
        return (std::max)(uint64_t{1}, sum);
    }
    return 4ULL;
}

uint64_t dim_extent_u64(const FuncNode &node, size_t dim_idx) {
    if (dim_idx < node.root_bounds.size()) {
        return static_cast<uint64_t>((std::max)(int64_t{1}, node.root_bounds[dim_idx].extent_est));
    }
    if (dim_idx == 0 && node.root_bounds.empty()) {
        return static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_points));
    }
    return 1ULL;
}

uint64_t extra_dims_extent_u64(const FuncNode &node) {
    uint64_t prod = 1ULL;
    for (size_t d = 2; d < node.root_bounds.size(); ++d) {
        prod = saturating_mul_u64(prod, dim_extent_u64(node, d));
    }
    return prod;
}

uint64_t estimated_root_points_u64(const FuncNode &node) {
    if (node.estimated_root_points > 0) {
        return static_cast<uint64_t>(node.estimated_root_points);
    }
    uint64_t pts = 1ULL;
    for (const auto &b : node.root_bounds) {
        pts = saturating_mul_u64(pts, static_cast<uint64_t>((std::max)(int64_t{1}, b.extent_est)));
    }
    return (std::max)(uint64_t{1}, pts);
}

uint64_t estimated_root_bytes_u64(const FuncNode &node) {
    const uint64_t computed = saturating_mul_u64(estimated_root_points_u64(node), bytes_per_point_u64(node));
    if (node.estimated_root_bytes > 0) {
        return (std::max)(static_cast<uint64_t>(node.estimated_root_bytes), uint64_t{1});
    }
    return (std::max)(uint64_t{1}, computed);
}

bool candidate_uses_gpu(const ScheduleTree &candidate,
                        const Subgraph &sg,
                        const FuncGraphInfo &dag,
                        const HardwareModel &hw_model) {
    if (hw_model.caps.is_gpu) {
        return true;
    }
    for (int f_idx : sg.func_indices) {
        if (f_idx < 0 || static_cast<size_t>(f_idx) >= dag.nodes.size()) {
            continue;
        }
        const FuncScheduleSpec *spec = find_spec(candidate, dag.nodes[f_idx]);
        if (!spec) {
            continue;
        }
        if (spec->memory_type == MemoryType::GPUShared) {
            return true;
        }
        for (const auto &st : spec->stages) {
            for (const auto &b : st.bindings) {
                if (b.annotation == LoopAnnotation::GPUBlock ||
                    b.annotation == LoopAnnotation::GPUThread ||
                    b.annotation == LoopAnnotation::GPULane) {
                    return true;
                }
            }
        }
    }
    return false;
}

std::map<std::string, uint64_t> compute_stage_var_extents(const FuncNode &node,
                                                          const FuncScheduleSpec &spec,
                                                          size_t stage_idx) {
    return compute_stage_loop_metadata(node, spec, stage_idx, /*root_extents_known=*/true).est_extent;
}

std::pair<uint64_t, uint64_t> infer_tile_xy(const FuncNode &node, const FuncScheduleSpec &spec) {
    const uint64_t w = dim_extent_u64(node, 0);
    const uint64_t h = dim_extent_u64(node, 1);

    uint64_t tx = static_cast<uint64_t>((std::max)(1, spec.tile_x));
    uint64_t ty = static_cast<uint64_t>((std::max)(1, spec.tile_y));

    if (!spec.stages.empty()) {
        const StageScheduleSpec &s0 = spec.stages[0];
        const std::string x_var = !node.root_bounds.empty() ? node.root_bounds[0].var : "";
        const std::string y_var = node.root_bounds.size() >= 2 ? node.root_bounds[1].var : "";

        if (tx <= 1 && !x_var.empty()) {
            for (const auto &sp : s0.splits) {
                if (!sp.is_rvar && sp.old_var == x_var) {
                    const int64_t eff_f = effective_split_factor_est(
                        sp, static_cast<int64_t>((std::min<uint64_t>)(w, uint64_t{1} << 60)));
                    if (eff_f > 1) {
                        tx = (std::max)(tx, static_cast<uint64_t>(eff_f));
                        break;
                    }
                }
            }
        }
        if (ty <= 1 && !y_var.empty()) {
            for (const auto &sp : s0.splits) {
                if (!sp.is_rvar && sp.old_var == y_var) {
                    const int64_t eff_f = effective_split_factor_est(
                        sp, static_cast<int64_t>((std::min<uint64_t>)(h, uint64_t{1} << 60)));
                    if (eff_f > 1) {
                        ty = (std::max)(ty, static_cast<uint64_t>(eff_f));
                        break;
                    }
                }
            }
        }
    }

    tx = (std::min)(w, (std::max)(uint64_t{1}, tx));
    ty = (std::min)(h, (std::max)(uint64_t{1}, ty));
    return {tx, ty};
}

bool is_channel_hoisted_outside_spatial_tile(const FuncNode &host_node,
                                             const FuncScheduleSpec &host_spec,
                                             const std::string &dim_var) {
    if (dim_var.empty() || host_spec.stages.empty() || host_spec.stages[0].reorder_vars.empty()) {
        return false;
    }
    const auto &rv = host_spec.stages[0].reorder_vars;  // Innermost to outermost
    const std::string x_var = !host_node.root_bounds.empty() ? host_node.root_bounds[0].var : "x";
    const std::string y_var = host_node.root_bounds.size() >= 2 ? host_node.root_bounds[1].var : "y";

    std::unordered_set<std::string> spatial_vars = {x_var, y_var};
    for (const auto &sp : host_spec.stages[0].splits) {
        if (spatial_vars.count(sp.old_var)) {
            spatial_vars.insert(sp.outer_var);
            spatial_vars.insert(sp.inner_var);
        }
    }
    for (const auto &fu : host_spec.stages[0].fuses) {
        if (spatial_vars.count(fu.var1) || spatial_vars.count(fu.var2)) {
            spatial_vars.insert(fu.fused_var);
        }
    }

    int last_spatial_pos = -1;
    int chan_pos = -1;
    for (size_t i = 0; i < rv.size(); ++i) {
        if (spatial_vars.count(rv[i])) {
            last_spatial_pos = static_cast<int>(i);
        }
        if (rv[i] == dim_var) {
            chan_pos = static_cast<int>(i);
        }
    }
    return chan_pos > last_spatial_pos && last_spatial_pos >= 0;
}

EdgeSpanInfo summarize_edge(const FuncNode &producer, const FuncNode &consumer) {
    EdgeSpanInfo info;
    bool found = false;
    for (const auto &e : consumer.incoming_edges) {
        if (e.producer_name != producer.name) {
            continue;
        }
        const uint64_t sx = (!e.stencil_span_per_dim.empty() && e.stencil_span_per_dim[0] > 0) ?
                                static_cast<uint64_t>(e.stencil_span_per_dim[0]) :
                                1ULL;
        const uint64_t sy = (e.stencil_span_per_dim.size() >= 2 && e.stencil_span_per_dim[1] > 0) ?
                                static_cast<uint64_t>(e.stencil_span_per_dim[1]) :
                                1ULL;
        if (!found) {
            info.span_x = sx;
            info.span_y = sy;
            info.decim = static_cast<uint64_t>((std::max)(1, e.decimation_factor));
            info.call_site_count = static_cast<uint64_t>((std::max)(1, e.call_site_count));
            info.is_downsample = e.is_downsample;
            info.is_upsample = e.is_upsample;
            info.has_gather = e.has_data_dependent_gather;
            info.is_pointwise = e.is_pointwise && sx == 1 && sy == 1 && !e.has_data_dependent_gather;
            info.is_separable = e.is_separable_x || e.is_separable_y;
            found = true;
            continue;
        }
        info.span_x = (std::max)(info.span_x, sx);
        info.span_y = (std::max)(info.span_y, sy);
        info.call_site_count = saturating_add_u64(
            info.call_site_count, static_cast<uint64_t>((std::max)(1, e.call_site_count)));
        info.decim = (std::max)(info.decim, static_cast<uint64_t>((std::max)(1, e.decimation_factor)));
        info.is_downsample = info.is_downsample || e.is_downsample;
        info.is_upsample = info.is_upsample || e.is_upsample;
        info.has_gather = info.has_gather || e.has_data_dependent_gather;
        info.is_pointwise = info.is_pointwise && e.is_pointwise && sx == 1 && sy == 1;
        info.is_separable = info.is_separable && (e.is_separable_x || e.is_separable_y);
    }
    return info;
}

int resolve_root_host_index(int start_idx,
                            const ScheduleTree &candidate,
                            const FuncGraphInfo &dag) {
    int curr = start_idx;
    for (size_t hop = 0; hop <= dag.nodes.size(); ++hop) {
        if (curr < 0 || static_cast<size_t>(curr) >= dag.nodes.size()) {
            return start_idx;
        }
        const FuncNode &node = dag.nodes[curr];
        const FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement == PlacementKind::ComputeRoot) {
            return curr;
        }
        const std::string target_name =
            !spec->compute_at_func.empty() ?
                spec->compute_at_func :
                (!spec->store_at_func.empty() ?
                     spec->store_at_func :
                     (!node.consumers.empty() ? node.consumers[0] : ""));
        if (target_name.empty()) {
            return curr;
        }
        const auto it = dag.name_to_index.find(target_name);
        if (it == dag.name_to_index.end() || it->second == curr) {
            return curr;
        }
        curr = it->second;
    }
    return start_idx;
}

SubgraphFootprintPlan compute_subgraph_footprints(const ScheduleTree &candidate,
                                                  const FuncGraphInfo &dag,
                                                  const TraceReport &trace,
                                                  const Subgraph &sg,
                                                  const HardwareProfile &hw) {
    SubgraphFootprintPlan plan;
    const std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());

    for (int f_idx : sg.func_indices) {
        if (f_idx < 0 || static_cast<size_t>(f_idx) >= dag.nodes.size()) {
            continue;
        }
        const FuncNode &node = dag.nodes[f_idx];
        const FuncScheduleSpec *spec = find_spec(candidate, node);
        PerFuncFootprint fp;
        fp.func_idx = f_idx;
        fp.root_host_idx = resolve_root_host_index(f_idx, candidate, dag);
        if (spec) {
            const auto [tx, ty] = infer_tile_xy(node, *spec);
            fp.tile_x = tx;
            fp.tile_y = ty;
            fp.req_box.resize(node.root_bounds.size(), 1);
            for (size_t d = 0; d < node.root_bounds.size(); ++d) {
                fp.req_box[d] = (std::max)(int64_t{1}, node.root_bounds[d].extent_est);
            }
            if (spec->placement == PlacementKind::ComputeRoot) {
                const StagingSpec *tile_sw = nullptr;
                for (const StagingSpec &vn : spec->stagings) {
                    if (vn.kind == StagingKind::SelfWrapRoot && vn.memory_type == MemoryType::Tile &&
                        !vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
                        tile_sw = &vn;
                        break;
                    }
                }
                if (tile_sw != nullptr) {
                    const uint64_t block_c = static_cast<uint64_t>(
                        (std::max)(1, tile_sw->bx) * (std::max)(1, tile_sw->reg_unroll_x) *
                        (std::max)(1, tile_sw->unroll_outer));
                    const uint64_t block_x = static_cast<uint64_t>(
                        (std::max)(1, tile_sw->by) * (std::max)(1, tile_sw->reg_unroll_y));
                    if (const FuncNode *anc_n = dag.find_node(tile_sw->anchor_func)) {
                        fp.root_host_idx = resolve_root_host_index(anc_n->topo_index, candidate, dag);
                    }
                    fp.req_tx = block_c;
                    fp.req_ty = block_x;
                    if (!fp.req_box.empty()) {
                        fp.req_box[0] = static_cast<int64_t>(block_c);
                    }
                    if (fp.req_box.size() >= 2) {
                        fp.req_box[1] = static_cast<int64_t>(block_x);
                    }
                    for (size_t d = 2; d < fp.req_box.size(); ++d) {
                        fp.req_box[d] = 1;
                    }
                } else {
                    fp.req_tx = tx;
                    fp.req_ty = ty;
                    if (!fp.req_box.empty()) {
                        fp.req_box[0] = static_cast<int64_t>(tx);
                    }
                    if (fp.req_box.size() >= 2) {
                        fp.req_box[1] = static_cast<int64_t>(ty);
                    }
                    if (!spec->stages.empty() && fp.req_box.size() >= 3) {
                        const StageScheduleSpec &st0 = spec->stages[0];
                        std::set<std::string> outer_task_vars;
                        for (const LoopBinding &lb : st0.bindings) {
                            if (lb.annotation == LoopAnnotation::GPUBlock ||
                                lb.annotation == LoopAnnotation::Parallel) {
                                outer_task_vars.insert(lb.var);
                            }
                        }
                        for (int pass = 0; pass < 3; ++pass) {
                            for (const FuseDirective &fd : st0.fuses) {
                                if (outer_task_vars.count(fd.fused_var)) {
                                    outer_task_vars.insert(fd.var1);
                                    outer_task_vars.insert(fd.var2);
                                }
                            }
                        }
                        for (size_t d = 0; d < node.root_bounds.size() && d < fp.req_box.size(); ++d) {
                            const std::string &vname = node.root_bounds[d].var;
                            if (outer_task_vars.count(vname)) {
                                fp.req_box[d] = 1;
                                continue;
                            }
                            for (const SplitDirective &sp : st0.splits) {
                                if (!sp.is_rvar && sp.old_var == vname && outer_task_vars.count(sp.outer_var)) {
                                    const int64_t eff_f =
                                        effective_split_factor_est(sp, node.root_bounds[d].extent_est);
                                    fp.req_box[d] = (std::min)(fp.req_box[d], (std::max)(int64_t{1}, eff_f));
                                    break;
                                }
                            }
                        }
                        fp.req_tx = static_cast<uint64_t>((std::max)(int64_t{1}, fp.req_box[0]));
                        if (fp.req_box.size() >= 2) {
                            fp.req_ty = static_cast<uint64_t>((std::max)(int64_t{1}, fp.req_box[1]));
                        }
                    }
                    plan.root_funcs.push_back(f_idx);
                }
            }
        }
        plan.by_func[f_idx] = fp;
    }

    // Reverse topological pass: consumers appear after producers in `sg.func_indices`.
    for (auto rit = sg.func_indices.rbegin(); rit != sg.func_indices.rend(); ++rit) {
        const int f_idx = *rit;
        const auto fp_it = plan.by_func.find(f_idx);
        if (fp_it == plan.by_func.end()) {
            continue;
        }
        PerFuncFootprint &fp = fp_it->second;
        const FuncNode &node = dag.nodes[f_idx];
        const FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }
        if (spec->placement == PlacementKind::ComputeRoot) {
            fp.recompute_rho = 1.0;
            fp.alloc_bytes = 0;
            continue;
        }

        const ConsumerTileDemand demand =
            accumulate_consumer_tile_demands(node, spec, fp, candidate, dag, sg_set, plan);
        fp.req_tx = demand.req_tx;
        fp.req_ty = demand.req_ty;
        fp.req_box = demand.req_box;
        fp.max_cons_span_y = demand.max_span_y;

        if (spec->placement == PlacementKind::ComputeInline) {
            const StagingSpec *wrap_edge = nullptr;
            for (const StagingSpec &vn : spec->stagings) {
                if (vn.kind == StagingKind::WrapEdge) {
                    wrap_edge = &vn;
                    break;
                }
            }
            if (wrap_edge != nullptr) {
                // `f.in(consumer)` stages the wrapper panel once per outer `RVar` / block tile
                // rather than re-evaluating `f` per consumer FMA iteration.
                fp.recompute_rho = 1.0;
                fp.alloc_bytes = wrap_edge->est_bytes;
                fp.active_l1_bytes = wrap_edge->est_bytes;
                continue;
            }
            double inline_rho = demand.inline_rho_sum;
            if (trace.trace_succeeded) {
                const auto tit = trace.func_summaries.find(node.name);
                if (tit != trace.func_summaries.end() && tit->second.empirical_reuse_per_store > 1.0) {
                    inline_rho = (std::max)(inline_rho, tit->second.empirical_reuse_per_store);
                }
            }
            fp.recompute_rho = (std::max)(1.0, inline_rho);
            fp.alloc_bytes = 0;
            fp.active_l1_bytes = 0;
            continue;
        }

        const uint64_t w = dim_extent_u64(node, 0);
        const uint64_t h = dim_extent_u64(node, 1);
        const int nat_lanes = hw.simd.natural_lanes(primary_type(node));
        const HostTileAnchor host = resolve_host_tile_anchor(fp, candidate, dag, plan);

        const uint64_t base_x = (std::max)(uint64_t{1}, (std::min)(w, host.tx));
        const uint64_t base_y = (std::max)(uint64_t{1}, (std::min)(h, host.ty));
        const uint64_t halo_x = fp.req_tx > base_x ? (fp.req_tx - base_x) : 0ULL;
        const uint64_t halo_y = fp.req_ty > base_y ? (fp.req_ty - base_y) : 0ULL;
        const double overlap_x =
            (base_x < w) ? static_cast<double>(base_x + halo_x) / static_cast<double>(base_x) : 1.0;
        const double overlap_y =
            (base_y < h) ? static_cast<double>(base_y + halo_y) / static_cast<double>(base_y) : 1.0;

        const std::string &alloc_anchor_var =
            (spec->placement == PlacementKind::StoreAtComputeAt) ? spec->store_at_var : spec->compute_at_var;
        const uint64_t eff_extra_ext =
            effective_unhoisted_extra_extent(node, fp, host, alloc_anchor_var);

        bool non_monotonic = false;
        if (trace.trace_succeeded) {
            const auto tit = trace.func_summaries.find(node.name);
            if (tit != trace.func_summaries.end()) {
                non_monotonic = tit->second.has_non_monotonic_access;
            }
        }

        if (spec->placement == PlacementKind::StoreAtComputeAt) {
            populate_sliding_window_footprint(
                node, *spec, host, eff_extra_ext, overlap_x, overlap_y, non_monotonic, nat_lanes, fp);
        } else {
            populate_compute_at_footprint(
                node, *spec, host, eff_extra_ext, overlap_x, overlap_y, nat_lanes, fp);
        }
    }

    return plan;
}

void collect_active_read_leaves(int consumer_idx,
                                uint64_t curr_tx,
                                uint64_t curr_ty,
                                const ScheduleTree &candidate,
                                const FuncGraphInfo &dag,
                                std::map<int, std::pair<uint64_t, uint64_t>> *leaf_boxes,
                                uint64_t *external_input_tile_bytes,
                                std::unordered_set<int> *visited) {
    if (!visited->insert(consumer_idx).second) {
        return;
    }
    const FuncNode &cnode = dag.nodes[consumer_idx];
    const bool has_func_inputs = !cnode.producers.empty() || !cnode.incoming_edges.empty();

    for (const std::string &pname : cnode.producers) {
        const auto pit = dag.name_to_index.find(pname);
        if (pit == dag.name_to_index.end()) {
            continue;
        }
        const int p_idx = pit->second;
        const FuncNode &pnode = dag.nodes[p_idx];
        const EdgeSpanInfo edge = summarize_edge(pnode, cnode);
        const PropagatedTileBox pbox =
            propagate_tile_across_edge(dag, curr_tx, curr_ty, nullptr, nullptr, cnode, pnode, edge);

        const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
        if (pspec && pspec->placement == PlacementKind::ComputeInline) {
            collect_active_read_leaves(p_idx, pbox.nx, pbox.ny, candidate, dag,
                                       leaf_boxes, external_input_tile_bytes, visited);
        } else {
            auto &box = (*leaf_boxes)[p_idx];
            box.first = (std::max)(box.first, pbox.nx);
            box.second = (std::max)(box.second, pbox.ny);
        }
    }

    if (has_func_inputs) {
        return;
    }
    int64_t total_loads = 0;
    for (const auto &st : cnode.stages) {
        total_loads += st.ops.loads;
    }
    if (total_loads <= 0) {
        return;
    }

    uint64_t in_bpp = 0;
    if (cnode.is_wrapper) {
        // An `ImageParam` wrapper reads only its own buffer, not every input of the pipeline.
        in_bpp = bytes_per_point_u64(cnode);
    } else {
        for (const auto &arg : dag.inferred_args) {
            if (arg.is_input() && arg.is_buffer()) {
                in_bpp += static_cast<uint64_t>((std::max)(1, arg.type.bytes()));
            }
        }
        if (in_bpp == 0) {
            in_bpp = bytes_per_point_u64(cnode);
        }
    }
    uint64_t extra_ext = 1ULL;
    for (size_t d = 2; d < cnode.root_bounds.size(); ++d) {
        const uint64_t ext = dim_extent_u64(cnode, d);
        if (ext <= 4ULL) {
            extra_ext = saturating_mul_u64(extra_ext, ext);
        }
    }
    const uint64_t ext_bytes = saturating_mul_u64(
        saturating_mul_u64(saturating_mul_u64(curr_tx, curr_ty), extra_ext), in_bpp);
    *external_input_tile_bytes = saturating_add_u64(*external_input_tile_bytes, ext_bytes);
}

uint64_t estimate_parallel_trips(const FuncNode &node,
                                 const FuncScheduleSpec &spec,
                                 uint64_t tx,
                                 uint64_t ty,
                                 bool is_gpu) {
    const StageScheduleSpec *st0 = find_stage_spec(spec, 0);
    if (st0 == nullptr) {
        return 1ULL;
    }
    const auto var_extents = compute_stage_var_extents(node, spec, 0);
    const LoopAnnotation target_ann = is_gpu ? LoopAnnotation::GPUBlock : LoopAnnotation::Parallel;
    const uint64_t w = dim_extent_u64(node, 0);
    const uint64_t h = dim_extent_u64(node, 1);

    uint64_t trips = 1ULL;
    bool found = false;
    for (const auto &b : st0->bindings) {
        if (b.annotation != target_ann) {
            continue;
        }
        found = true;
        const auto it = var_extents.find(b.var);
        uint64_t ext = 1ULL;
        if (it != var_extents.end()) {
            ext = it->second;
        } else if (b.var.find("tile") != std::string::npos ||
                   b.var.find("fused") != std::string::npos) {
            ext = saturating_mul_u64(ceil_div_u64(w, tx), ceil_div_u64(h, ty));
        } else if (!b.var.empty() && b.var[0] == 'y') {
            ext = ceil_div_u64(h, ty);
        } else if (!b.var.empty() && b.var[0] == 'x') {
            ext = ceil_div_u64(w, tx);
        } else {
            ext = (std::max)(uint64_t{1}, ceil_div_u64(h, ty));
        }
        trips = saturating_mul_u64(trips, (std::max)(uint64_t{1}, ext));
    }
    return found ? (std::max)(uint64_t{1}, trips) : 1ULL;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
