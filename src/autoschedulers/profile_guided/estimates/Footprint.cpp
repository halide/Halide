// Footprint estimation model: per-Func tile/halo propagation, sliding-window ring buffers,
// parallel trip counts, and recompute multipliers across a subgraph.

#include "estimates/Footprint.h"

#include "analysis/Dataflow.h"
#include "schedule/Simulation.h"
#include "util/FuncBitSet.h"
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

constexpr uint64_t kMaxAutoFoldRows = 256;
constexpr uint64_t kMaxRecomputedChannels = 4;

bool is_root_sentinel(const std::string &v) {
    return v == "root" || v == "__root";
}

bool edge_matches_producer(const EdgeFootprint &ef, const FuncNode &producer) {
    return (ef.producer_idx != kInvalidFuncId && producer.topo_index >= 0) ?
               (ef.producer_idx == producer.topo_index) :
               (ef.producer_name == producer.name);
}

std::string primary_dim_var(const FuncNode &node, const StageScheduleSpec &st) {
    if (!node.root_bounds.empty()) return node.root_bounds[0].var;
    const StageDimsInfo dims = extract_stage_dims(node, nullptr, st.stage_index);
    return !dims.pure_dims.empty() ? dims.pure_dims[0].var : std::string{};
}

bool stage_tiles_dim0_at_or_outside(const FuncNode &host_node,
                                    const StageScheduleSpec &hst,
                                    const std::string &at_var,
                                    bool *found_var_out) {
    *found_var_out = false;
    const std::string x_dim = primary_dim_var(host_node, hst);
    if (x_dim.empty()) return false;

    std::unordered_set<std::string> x_vars = {x_dim}, x_outer_vars;
    for (const SplitDirective &sp : hst.splits) {
        if (!sp.is_rvar && x_vars.count(sp.old_var)) {
            x_vars.insert(sp.inner_var);
            x_vars.insert(sp.outer_var);
            x_outer_vars.insert(sp.outer_var);
        }
    }
    for (const FuseDirective &fu : hst.fuses) {
        if (x_vars.count(fu.var1) && x_vars.count(fu.var2)) x_vars.insert(fu.fused_var);
        if (x_outer_vars.count(fu.var1) || x_outer_vars.count(fu.var2)) x_outer_vars.insert(fu.fused_var);
    }

    auto scan_outer = [&](const auto &seq, auto &&name_of) -> bool {
        for (size_t i = 0; i < seq.size(); ++i) {
            if (name_of(seq[i]) != at_var) continue;
            *found_var_out = true;
            for (size_t k = i; k < seq.size(); ++k) {
                if (x_outer_vars.count(name_of(seq[k]))) return true;
            }
            return false;
        }
        return false;
    };

    const SimulatedStage sim = simulate_stage_loops(host_node, nullptr, hst);
    if (sim.valid && scan_outer(sim.inner_to_outer, [](const SimulatedLoop &sl) -> const std::string & { return sl.var; })) {
        return true;
    }
    if (*found_var_out) return false;
    return !hst.reorder_vars.empty() &&
           scan_outer(hst.reorder_vars, [](const std::string &v) -> const std::string & { return v; });
}

bool is_x_tiled_outside_store_var(const FuncNode &host_node,
                                  const FuncScheduleSpec &host_spec,
                                  const std::string &store_at_var,
                                  uint64_t host_tx,
                                  int natural_lanes) {
    if (host_tx >= dim_extent_u64(host_node, 0) || store_at_var.empty() || is_root_sentinel(store_at_var)) {
        return false;
    }
    if (const StageScheduleSpec *s0 = find_stage_spec(host_spec, 0)) {
        bool found = false;
        const bool tiled = stage_tiles_dim0_at_or_outside(host_node, *s0, store_at_var, &found);
        if (found) return tiled;
    }
    for (const StageScheduleSpec &hst : host_spec.stages) {
        if (hst.stage_index == 0) continue;
        bool found = false;
        const bool tiled = stage_tiles_dim0_at_or_outside(host_node, hst, store_at_var, &found);
        if (found) return tiled;
    }
    return host_tx > static_cast<uint64_t>((std::max)(1, natural_lanes * 2));
}

bool is_inner_subtile_compute_at(const FuncNode &anchor_node,
                                 const FuncScheduleSpec &anchor_spec,
                                 const std::string &compute_at_var) {
    if (compute_at_var.empty() || is_root_sentinel(compute_at_var)) return false;
    for (const StageScheduleSpec &hst : anchor_spec.stages) {
        const SimulatedStage sim = simulate_stage_loops(anchor_node, nullptr, hst);
        if (!sim.valid) continue;
        const auto it = std::find_if(sim.inner_to_outer.begin(), sim.inner_to_outer.end(),
                                     [&](const SimulatedLoop &sl) { return sl.var == compute_at_var; });
        if (it == sim.inner_to_outer.end()) continue;
        if (it->is_rvar || it->annotation == LoopAnnotation::GPUBlock ||
            it->annotation == LoopAnnotation::GPUThread || it->annotation == LoopAnnotation::GPULane ||
            it->annotation == LoopAnnotation::Vectorize || it->annotation == LoopAnnotation::Unroll) {
            return false;
        }
        const int d = it->origin_dim;
        const std::string orig_var = (d == 0) ? primary_dim_var(anchor_node, hst) :
                                     (d > 0 && static_cast<size_t>(d) < anchor_node.root_bounds.size()) ?
                                                anchor_node.root_bounds[static_cast<size_t>(d)].var :
                                                std::string{};
        if (d < 0 || orig_var.empty() || orig_var == compute_at_var) return false;
        if (d == 0) return true;
        return anchor_node.root_bounds.size() >= 3 && dim_extent_u64(anchor_node, 0) <= 4ULL &&
               std::any_of(sim.inner_to_outer.begin(), sim.inner_to_outer.end(), [d](const SimulatedLoop &sl) {
                   return sl.annotation == LoopAnnotation::Vectorize && sl.origin_dim == d;
               });
    }
    return false;
}

struct PropagatedTileBox {
    uint64_t nx = 1;
    uint64_t ny = 1;
    std::vector<int64_t> full_box;
};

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
            cons_box[d] = (cons_full_box && d < cons_full_box->size() && (*cons_full_box)[d] > 0) ?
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
        std::vector<int64_t> p_box =
            compute_direct_producer_box_extents(dag, prod_node, cons_node, cons_box, fixed_rvar_extents, &direct_matched);
        if (!direct_matched) {
            p_box = compute_exact_producer_box_extents(dag, prod_node, cons_node, cons_box, fixed_rvar_extents);
        }
        out.nx = !p_box.empty() ? (std::min)(w_p, static_cast<uint64_t>((std::max)(int64_t{1}, p_box[0]))) : 1ULL;
        out.ny = p_box.size() >= 2 ? (std::min)(h_p, static_cast<uint64_t>((std::max)(int64_t{1}, p_box[1]))) : 1ULL;
        out.full_box = std::move(p_box);
        return out;
    }

    if (edge.has_gather) {
        out.nx = w_p;
        out.ny = h_p;
        return out;
    }
    uint64_t need_x = cons_tx, need_y = cons_ty;
    if (edge.is_downsample && edge.decim > 1) {
        need_x = saturating_mul_u64(cons_tx, edge.decim);
        need_y = saturating_mul_u64(cons_ty, edge.decim);
    } else if (edge.is_upsample && edge.decim > 1) {
        need_x = ceil_div_u64(cons_tx, edge.decim);
        need_y = ceil_div_u64(cons_ty, edge.decim);
    }
    out.nx = (std::max)(uint64_t{1}, (std::min)(w_p, saturating_add_u64(need_x, edge.span_x - 1)));
    out.ny = (std::max)(uint64_t{1}, (std::min)(h_p, saturating_add_u64(need_y, edge.span_y - 1)));
    if (!out.full_box.empty()) out.full_box[0] = static_cast<int64_t>(out.nx);
    if (out.full_box.size() >= 2) out.full_box[1] = static_cast<int64_t>(out.ny);
    return out;
}

double compute_outer_channel_recompute(const FuncNode &host_node,
                                       const FuncScheduleSpec &host_spec,
                                       const std::string &anchor_var) {
    if (host_node.root_bounds.size() < 3 || host_spec.stages.empty()) return 1.0;
    const uint64_t c_ext = dim_extent_u64(host_node, 2);
    if (c_ext < 2 || c_ext > kMaxRecomputedChannels) return 1.0;

    const StageScheduleSpec &s0 = host_spec.stages[0];
    std::unordered_map<std::string, uint64_t> c_factor_in_var{{host_node.root_bounds[2].var, c_ext}};
    for (const auto &sp : s0.splits) {
        if (auto it = c_factor_in_var.find(sp.old_var); it != c_factor_in_var.end()) {
            const uint64_t parent = it->second;
            const uint64_t f = static_cast<uint64_t>(
                effective_split_factor_est(sp, static_cast<int64_t>((std::min<uint64_t>)(parent, uint64_t{1} << 60))));
            c_factor_in_var.erase(it);
            c_factor_in_var[sp.inner_var] = (std::min)(parent, f);
            c_factor_in_var[sp.outer_var] = ceil_div_u64(parent, f);
        }
    }
    for (const auto &fu : s0.fuses) {
        const uint64_t f1 = c_factor_in_var.count(fu.var1) ? c_factor_in_var[fu.var1] : 1ULL;
        const uint64_t f2 = c_factor_in_var.count(fu.var2) ? c_factor_in_var[fu.var2] : 1ULL;
        if (f1 > 1 || f2 > 1) c_factor_in_var[fu.fused_var] = saturating_mul_u64(f1, f2);
    }

    const auto &rv = s0.reorder_vars;
    const auto ait = std::find(rv.begin(), rv.end(), anchor_var);
    if (ait == rv.end()) return 1.0;

    uint64_t prod = 1ULL;
    for (auto it = ait; it != rv.end(); ++it) {
        if (const auto cit = c_factor_in_var.find(*it); cit != c_factor_in_var.end() && cit->second > 1) {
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

ConsumerTileDemand accumulate_consumer_tile_demands(const FuncNode &node,
                                                    const FuncScheduleSpec *prod_spec,
                                                    const PerFuncFootprint &fp,
                                                    const ScheduleTree &candidate,
                                                    const FuncGraphInfo &dag,
                                                    const FuncBitSet &sg_mask,
                                                    const SubgraphFootprintPlan &plan) {
    const uint64_t w = dim_extent_u64(node, 0), h = dim_extent_u64(node, 1);
    uint64_t max_need_x = 0, max_need_y = 0, max_span_y = 1;
    std::vector<int64_t> max_box(node.root_bounds.size(), 1);
    double inline_rho_sum = 0.0;
    int matched_consumers = 0;

    detail::for_each_direct_consumer_id(dag, node, [&](FuncId c_idx) {
        if (!sg_mask.test(c_idx)) return;
        const FuncNode *cons_ptr = dag.node_at(c_idx);
        const auto cfp_it = plan.by_func.find(c_idx);
        if (!cons_ptr || cfp_it == plan.by_func.end()) return;
        const FuncNode &cons_node = *cons_ptr;
        const FuncScheduleSpec *cons_spec = candidate.spec_for(cons_node);
        const PerFuncFootprint &cons_fp = cfp_it->second;
        const EdgeSpanInfo edge = summarize_edge(node, cons_node);

        std::map<std::string, int64_t> fixed_rv;
        if (cons_spec && prod_spec && prod_spec->placement == PlacementKind::ComputeAt &&
            prod_spec->compute_at_func == cons_node.name && !prod_spec->compute_at_var.empty()) {
            for (const StageScheduleSpec &cst : cons_spec->stages) {
                if (auto lfp = compute_loop_footprint(cons_node, nullptr, cst, prod_spec->compute_at_var)) {
                    fixed_rv = std::move(lfp->rvar_slices);
                    break;
                }
            }
        }

        max_span_y = (std::max)(max_span_y, edge.span_y);
        const PropagatedTileBox pbox = propagate_tile_across_edge(
            dag, cons_fp.req_tx > 0 ? cons_fp.req_tx : cons_fp.tile_x,
            cons_fp.req_ty > 0 ? cons_fp.req_ty : cons_fp.tile_y,
            cons_fp.req_box.empty() ? nullptr : &cons_fp.req_box,
            fixed_rv.empty() ? nullptr : &fixed_rv, cons_node, node, edge);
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
                if (!edge_matches_producer(ef, node) || ef.consumer_stage < 0) continue;
                if (const StageAnalysis *cons_sa = find_stage_analysis(cons_node, ef.consumer_stage)) {
                    uint64_t rpts = 1ULL;
                    for (const DimBound &rv : cons_sa->rvars) {
                        rpts = saturating_mul_u64(rpts, static_cast<uint64_t>((std::max<int64_t>)(1, rv.extent_est)));
                    }
                    max_rdom_pts = (std::max)(max_rdom_pts, rpts);
                }
            }
            taps = (std::min)(span_taps, static_cast<double>(saturating_mul_u64((std::max)(uint64_t{1}, edge.call_site_count), max_rdom_pts)));
        }
        const double pts_ratio = static_cast<double>(estimated_root_points_u64(cons_node)) /
                                 static_cast<double>((std::max)(uint64_t{1}, estimated_root_points_u64(node)));
        const bool is_1tap_interleave =
            edge.call_site_count == 1 && edge.span_x <= 1 && edge.span_y <= 1 &&
            std::any_of(cons_node.incoming_edges.begin(), cons_node.incoming_edges.end(),
                        [&](const EdgeFootprint &ef) { return edge_matches_producer(ef, node) && ef.is_upsample; });
        const bool is_channel_mux_branch =
            edge.call_site_count == 1 && edge.span_x <= 1 && edge.span_y <= 1 &&
            node.root_bounds.size() == 2 && cons_node.root_bounds.size() == 3 &&
            (cons_node.producer_indices.size() >= 2 || cons_node.producers.size() >= 2) &&
            dim_extent_u64(cons_node, 0) == w && dim_extent_u64(cons_node, 1) == h;
        inline_rho_sum += cons_fp.recompute_rho * taps * ((is_1tap_interleave || is_channel_mux_branch) ? 1.0 : pts_ratio);
        ++matched_consumers;
    });

    if (matched_consumers == 0) {
        uint64_t host_tx = fp.tile_x, host_ty = fp.tile_y;
        if (const FuncNode *hnode = dag.node_at(fp.root_host_idx)) {
            if (const FuncScheduleSpec *hspec = candidate.spec_for(*hnode)) {
                const auto [htx, hty] = infer_tile_xy(*hnode, *hspec);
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
    if (!max_box.empty()) max_box[0] = static_cast<int64_t>(demand.req_tx);
    if (max_box.size() >= 2) max_box[1] = static_cast<int64_t>(demand.req_ty);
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

HostTileAnchor resolve_host_tile_anchor(const PerFuncFootprint &fp,
                                        const ScheduleTree &candidate,
                                        const FuncGraphInfo &dag,
                                        const SubgraphFootprintPlan &plan) {
    HostTileAnchor anchor{dag.node_at(fp.root_host_idx), nullptr, nullptr, 1.0, fp.tile_x, fp.tile_y};
    if (!anchor.node) return anchor;
    anchor.spec = candidate.spec_for(*anchor.node);
    if (const auto hit = plan.by_func.find(fp.root_host_idx); hit != plan.by_func.end()) {
        anchor.fp = &hit->second;
        anchor.rho = hit->second.recompute_rho;
        anchor.tx = hit->second.tile_x;
        anchor.ty = hit->second.tile_y;
    } else if (anchor.spec) {
        std::tie(anchor.tx, anchor.ty) = infer_tile_xy(*anchor.node, *anchor.spec);
    }
    return anchor;
}

bool host_extra_dim_at_or_outside_anchor(const FuncNode &host_node,
                                         const FuncScheduleSpec &host_spec,
                                         size_t d,
                                         const std::string &anchor_var) {
    if (d >= host_node.root_bounds.size()) return false;
    const std::string &hd_var = host_node.root_bounds[d].var;
    if (hd_var == anchor_var || is_channel_hoisted_outside_spatial_tile(host_node, host_spec, hd_var)) return true;
    return !host_spec.stages.empty() &&
           std::any_of(host_spec.stages[0].fuses.begin(), host_spec.stages[0].fuses.end(), [&](const FuseDirective &fu) {
               return fu.fused_var == anchor_var && (fu.var1 == hd_var || fu.var2 == hd_var);
           });
}

double compute_reduction_over_outer_extra_dim_recompute(const FuncNode &node,
                                                        const PerFuncFootprint &fp,
                                                        const HostTileAnchor &host,
                                                        const std::string &anchor_var) {
    if (!host.node || !host.spec || !host.fp || anchor_var.empty() || is_root_sentinel(anchor_var)) return 1.0;
    const size_t n_extra = (std::min)((std::min)(node.root_bounds.size(), host.node->root_bounds.size()),
                                      (std::min)(fp.req_box.size(), host.fp->req_box.size()));
    double factor = 1.0;
    for (size_t d = 2; d < n_extra; ++d) {
        const bool host_sliced_d = (host.fp->req_box[d] == 1 || host.node->root_bounds[d].var == anchor_var);
        if (host_sliced_d && fp.req_box[d] > 1 &&
            host_extra_dim_at_or_outside_anchor(*host.node, *host.spec, d, anchor_var)) {
            factor *= static_cast<double>((std::max)(uint64_t{1}, (std::min)(dim_extent_u64(*host.node, d), static_cast<uint64_t>(fp.req_box[d]))));
        }
    }
    return factor;
}

uint64_t effective_unhoisted_extra_extent(const FuncNode &node,
                                          const PerFuncFootprint &fp,
                                          const HostTileAnchor &host,
                                          const std::string &alloc_anchor_var) {
    uint64_t eff_extra_ext = extra_dims_extent_u64(node);
    if (fp.req_box.size() >= 3) {
        uint64_t sliced_prod = 1ULL;
        for (size_t d = 2; d < fp.req_box.size(); ++d) {
            sliced_prod = saturating_mul_u64(sliced_prod, static_cast<uint64_t>((std::max)(int64_t{1}, fp.req_box[d])));
        }
        eff_extra_ext = (std::min)(eff_extra_ext, sliced_prod);
    }
    if (!host.node || !host.spec || node.root_bounds.size() < 3 || host.node->root_bounds.size() < 3 ||
        alloc_anchor_var.empty() || is_root_sentinel(alloc_anchor_var)) {
        return eff_extra_ext;
    }
    for (size_t d = 2; d < (std::min)(node.root_bounds.size(), host.node->root_bounds.size()); ++d) {
        const bool host_sliced_d = (host.fp && d < host.fp->req_box.size() && host.fp->req_box[d] == 1) ||
                                   host.node->root_bounds[d].var == alloc_anchor_var;
        if (host_sliced_d && d < fp.req_box.size() && fp.req_box[d] > 1) continue;
        if (host_extra_dim_at_or_outside_anchor(*host.node, *host.spec, d, alloc_anchor_var) &&
            dim_extent_u64(node, d) == dim_extent_u64(*host.node, d)) {
            eff_extra_ext = (std::max)(uint64_t{1}, eff_extra_ext / (std::max)(uint64_t{1}, dim_extent_u64(node, d)));
        }
    }
    return eff_extra_ext;
}

// Unified footprint estimator for `StoreAtComputeAt` sliding-window and `ComputeAt` tile/strip producers.
void populate_nested_footprint(const FuncNode &node,
                               const FuncScheduleSpec &spec,
                               const HostTileAnchor &host,
                               const FuncNode *anchor_node,
                               const FuncScheduleSpec *anchor_spec,
                               uint64_t eff_extra_ext,
                               double overlap_x,
                               double overlap_y,
                               bool non_monotonic,
                               int nat_lanes,
                               PerFuncFootprint &fp) {
    const bool is_sliding = (spec.placement == PlacementKind::StoreAtComputeAt);
    const uint64_t w = dim_extent_u64(node, 0), h = dim_extent_u64(node, 1);
    const uint64_t bpp = bytes_per_point_u64(node);
    const std::string &x_tile_var = is_sliding ? spec.store_at_var : spec.compute_at_var;
    const bool x_untiled = host.node && host.spec &&
                           !is_x_tiled_outside_store_var(*host.node, *host.spec, x_tile_var, host.tx, nat_lanes);

    const double eff_overlap_x = x_untiled ? 1.0 : overlap_x;
    const double eff_overlap_y = (is_sliding && !non_monotonic && is_root_sentinel(spec.store_at_var)) ? 1.0 : overlap_y;

    double channel_recompute = 1.0;
    if (host.node && host.spec && host.node->root_bounds.size() >= 3 &&
        node.root_bounds.size() < host.node->root_bounds.size()) {
        channel_recompute = compute_outer_channel_recompute(*host.node, *host.spec, spec.compute_at_var);
    }
    channel_recompute *= compute_reduction_over_outer_extra_dim_recompute(node, fp, host, spec.compute_at_var);

    uint64_t alloc_x = (is_sliding && x_untiled) ? w : fp.req_tx;
    uint64_t alloc_y = fp.req_ty;
    if (!is_sliding && !spec.bound_extents.empty()) {
        const std::vector<std::string> pargs = get_pure_storage_args(node);
        uint64_t bound_extra = 1ULL;
        bool has_bound_extra = false;
        for (size_t d = 0; d < pargs.size(); ++d) {
            uint64_t d_ext = dim_extent_u64(node, d);
            for (const BoundExtentSpec &be : spec.bound_extents) {
                if (be.dim_var == pargs[d] && be.extent > 0) {
                    d_ext = (std::min)(d_ext, static_cast<uint64_t>(be.extent));
                    has_bound_extra |= (d >= 2);
                    break;
                }
            }
            if (d == 0) alloc_x = (std::min)(alloc_x, d_ext);
            else if (d == 1)
                alloc_y = (std::min)(alloc_y, d_ext);
            else
                bound_extra = saturating_mul_u64(bound_extra, d_ext);
        }
        if (has_bound_extra) eff_extra_ext = (std::min)(eff_extra_ext, bound_extra);
    }

    if (spec.align_modulus > 1) alloc_x = align_up_u64(alloc_x, static_cast<uint64_t>(spec.align_modulus));

    if (spec.fold_storage.has_value() && spec.fold_storage->factor > 0) {
        alloc_y = (std::min)(alloc_y, static_cast<uint64_t>(spec.fold_storage->factor));
    } else if (is_sliding) {
        if (is_root_sentinel(spec.store_at_var)) {
            alloc_y = h;
        } else if (!non_monotonic) {
            const uint64_t base_y = (std::max)(uint64_t{1}, (std::min)(h, host.ty));
            const uint64_t cum_halo_y = fp.req_ty > base_y ? (fp.req_ty - base_y) : 0ULL;
            const uint64_t warmup_rows =
                (std::max)(uint64_t{2}, (std::max)(uint64_t{1} + cum_halo_y, fp.max_cons_span_y + uint64_t{1}));
            uint64_t auto_fold_rows = 1ULL;
            while (auto_fold_rows < warmup_rows && auto_fold_rows < kMaxAutoFoldRows)
                auto_fold_rows <<= 1;
            alloc_y = (std::min)(alloc_y, auto_fold_rows);
        }
    }

    const uint64_t eff_alloc_y = is_sliding ? (std::max)(uint64_t{1}, alloc_y) : alloc_y;
    fp.alloc_bytes = saturating_mul_u64(saturating_mul_u64(saturating_mul_u64(alloc_x, eff_alloc_y), eff_extra_ext), bpp);
    if (!is_sliding && !node.is_output) {
        fp.alloc_bytes = (std::min)(fp.alloc_bytes, saturating_mul_u64(estimated_root_bytes_u64(node), 2ULL));
    }

    const FuncNode *eff_anc_node = anchor_node ? anchor_node : host.node;
    const FuncScheduleSpec *eff_anc_spec = anchor_spec ? anchor_spec : host.spec;
    const bool inner_subtile_site =
        !is_sliding && (spec.memory_type == MemoryType::Stack ||
                        (eff_anc_node && eff_anc_spec &&
                         is_inner_subtile_compute_at(*eff_anc_node, *eff_anc_spec, spec.compute_at_var)));
    if (inner_subtile_site) {
        fp.active_l1_bytes = fp.alloc_bytes;
    } else {
        const uint64_t active_rows = (std::min)((std::max)(uint64_t{1}, alloc_y), (std::max)(uint64_t{1}, fp.max_cons_span_y));
        const uint64_t active_x = !is_sliding ? alloc_x :
                                                (spec.align_modulus > 1 ? align_up_u64(fp.req_tx, static_cast<uint64_t>(spec.align_modulus)) :
                                                                          fp.req_tx);
        fp.active_l1_bytes = saturating_mul_u64(saturating_mul_u64(saturating_mul_u64(active_x, active_rows), eff_extra_ext), bpp);
    }
    fp.recompute_rho = (std::max)(1.0, host.rho * eff_overlap_x * eff_overlap_y * channel_recompute);
}

}  // namespace

Type primary_type(const FuncNode &node) {
    if (!node.output_types.empty()) return node.output_types[0];
    const int elem_bits = (std::max)(1, node.bytes_per_point / (std::max)(1, node.num_tuple_elements)) * 8;
    return (elem_bits == 8 || elem_bits == 16 || elem_bits == 64) ? UInt(elem_bits) : Float(32);
}

uint64_t bytes_per_point_u64(const FuncNode &node) {
    if (node.bytes_per_point > 0) return static_cast<uint64_t>(node.bytes_per_point);
    if (!node.output_types.empty()) {
        uint64_t sum = 0;
        for (const Type &t : node.output_types)
            sum += static_cast<uint64_t>((std::max)(1, t.bytes()));
        return (std::max)(uint64_t{1}, sum);
    }
    return 4ULL;
}

uint64_t dim_extent_u64(const FuncNode &node, size_t dim_idx) {
    if (dim_idx < node.root_bounds.size()) {
        return static_cast<uint64_t>((std::max)(int64_t{1}, node.root_bounds[dim_idx].extent_est));
    }
    return (dim_idx == 0 && node.root_bounds.empty()) ?
               static_cast<uint64_t>((std::max)(int64_t{1}, node.estimated_root_points)) :
               1ULL;
}

uint64_t extra_dims_extent_u64(const FuncNode &node) {
    uint64_t prod = 1ULL;
    for (size_t d = 2; d < node.root_bounds.size(); ++d)
        prod = saturating_mul_u64(prod, dim_extent_u64(node, d));
    return prod;
}

uint64_t estimated_root_points_u64(const FuncNode &node) {
    if (node.estimated_root_points > 0) return static_cast<uint64_t>(node.estimated_root_points);
    uint64_t pts = 1ULL;
    for (const auto &b : node.root_bounds)
        pts = saturating_mul_u64(pts, static_cast<uint64_t>((std::max)(int64_t{1}, b.extent_est)));
    return (std::max)(uint64_t{1}, pts);
}

uint64_t estimated_root_bytes_u64(const FuncNode &node) {
    const uint64_t computed = saturating_mul_u64(estimated_root_points_u64(node), bytes_per_point_u64(node));
    return (std::max)(uint64_t{1}, node.estimated_root_bytes > 0 ? static_cast<uint64_t>(node.estimated_root_bytes) : computed);
}

bool candidate_uses_gpu(const ScheduleTree &candidate,
                        const Subgraph &sg,
                        const FuncGraphInfo &dag,
                        const HardwareModel &hw_model) {
    if (hw_model.caps.is_gpu) return true;
    for (int f_idx : sg.func_indices) {
        const FuncNode *node = dag.node_at(f_idx);
        const FuncScheduleSpec *spec = node ? candidate.spec_for(*node) : nullptr;
        if (!spec) continue;
        if (spec->memory_type == MemoryType::GPUShared) return true;
        for (const auto &st : spec->stages) {
            if (std::any_of(st.bindings.begin(), st.bindings.end(), [](const LoopBinding &b) {
                    return b.annotation == LoopAnnotation::GPUBlock ||
                           b.annotation == LoopAnnotation::GPUThread ||
                           b.annotation == LoopAnnotation::GPULane;
                })) {
                return true;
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
    auto infer_dim = [&](size_t d, int base_tile) -> uint64_t {
        const uint64_t ext = dim_extent_u64(node, d);
        uint64_t t = static_cast<uint64_t>((std::max)(1, base_tile));
        if (t <= 1 && !spec.stages.empty() && d < node.root_bounds.size() && !node.root_bounds[d].var.empty()) {
            const std::string &dvar = node.root_bounds[d].var;
            for (const auto &sp : spec.stages[0].splits) {
                if (!sp.is_rvar && sp.old_var == dvar) {
                    const int64_t eff_f = effective_split_factor_est(
                        sp, static_cast<int64_t>((std::min<uint64_t>)(ext, uint64_t{1} << 60)));
                    if (eff_f > 1) {
                        t = (std::max)(t, static_cast<uint64_t>(eff_f));
                        break;
                    }
                }
            }
        }
        return (std::min)(ext, (std::max)(uint64_t{1}, t));
    };
    return {infer_dim(0, spec.tile_x), infer_dim(1, spec.tile_y)};
}

bool is_channel_hoisted_outside_spatial_tile(const FuncNode &host_node,
                                             const FuncScheduleSpec &host_spec,
                                             const std::string &dim_var) {
    if (dim_var.empty() || host_spec.stages.empty() || host_spec.stages[0].reorder_vars.empty()) return false;
    const auto &s0 = host_spec.stages[0];
    std::unordered_set<std::string> spatial_vars = {
        !host_node.root_bounds.empty() ? host_node.root_bounds[0].var : "x",
        host_node.root_bounds.size() >= 2 ? host_node.root_bounds[1].var : "y",
    };
    for (const auto &sp : s0.splits) {
        if (spatial_vars.count(sp.old_var)) {
            spatial_vars.insert(sp.outer_var);
            spatial_vars.insert(sp.inner_var);
        }
    }
    for (const auto &fu : s0.fuses) {
        if (spatial_vars.count(fu.var1) || spatial_vars.count(fu.var2)) spatial_vars.insert(fu.fused_var);
    }

    int last_spatial_pos = -1, chan_pos = -1;
    for (size_t i = 0; i < s0.reorder_vars.size(); ++i) {
        if (spatial_vars.count(s0.reorder_vars[i])) last_spatial_pos = static_cast<int>(i);
        if (s0.reorder_vars[i] == dim_var) chan_pos = static_cast<int>(i);
    }
    return chan_pos > last_spatial_pos && last_spatial_pos >= 0;
}

EdgeSpanInfo summarize_edge(const FuncNode &producer, const FuncNode &consumer) {
    EdgeSpanInfo info;
    bool found = false;
    for (const auto &e : consumer.incoming_edges) {
        if (!edge_matches_producer(e, producer)) continue;
        const uint64_t sx = (!e.stencil_span_per_dim.empty() && e.stencil_span_per_dim[0] > 0) ?
                                static_cast<uint64_t>(e.stencil_span_per_dim[0]) :
                                1ULL;
        const uint64_t sy = (e.stencil_span_per_dim.size() >= 2 && e.stencil_span_per_dim[1] > 0) ?
                                static_cast<uint64_t>(e.stencil_span_per_dim[1]) :
                                1ULL;
        const uint64_t cs = static_cast<uint64_t>((std::max)(1, e.call_site_count));
        const uint64_t dec = static_cast<uint64_t>((std::max)(1, e.decimation_factor));
        const bool sep = e.is_separable_x || e.is_separable_y;
        info.span_x = found ? (std::max)(info.span_x, sx) : sx;
        info.span_y = found ? (std::max)(info.span_y, sy) : sy;
        info.decim = found ? (std::max)(info.decim, dec) : dec;
        info.call_site_count = found ? saturating_add_u64(info.call_site_count, cs) : cs;
        info.is_downsample = found ? (info.is_downsample || e.is_downsample) : e.is_downsample;
        info.is_upsample = found ? (info.is_upsample || e.is_upsample) : e.is_upsample;
        info.has_gather = found ? (info.has_gather || e.has_data_dependent_gather) : e.has_data_dependent_gather;
        info.is_pointwise = (found ? info.is_pointwise : !e.has_data_dependent_gather) && e.is_pointwise && sx == 1 && sy == 1;
        info.is_separable = found ? (info.is_separable && sep) : sep;
        found = true;
    }
    return info;
}

int resolve_root_host_index(int start_idx, const ScheduleTree &candidate, const FuncGraphInfo &dag) {
    int curr = start_idx;
    for (size_t hop = 0; hop <= dag.nodes.size(); ++hop) {
        const FuncNode *node = dag.node_at(curr);
        if (!node) return start_idx;
        const FuncScheduleSpec *spec = candidate.spec_for(*node);
        if (!spec || spec->placement == PlacementKind::ComputeRoot) return curr;
        const std::string &anchor_name =
            !spec->compute_at_func.empty() ? spec->compute_at_func : spec->store_at_func;
        const FuncId next = !anchor_name.empty()            ? dag.find_node_index(anchor_name) :
                            !node->consumer_indices.empty() ? node->consumer_indices[0] :
                            !node->consumers.empty()        ? dag.find_node_index(node->consumers[0]) :
                                                              kInvalidFuncId;
        if (next == kInvalidFuncId || next == curr) return curr;
        curr = next;
    }
    return start_idx;
}

SubgraphFootprintPlan compute_subgraph_footprints(const ScheduleTree &candidate,
                                                  const FuncGraphInfo &dag,
                                                  const TraceReport &trace,
                                                  const Subgraph &sg,
                                                  const HardwareProfile &hw) {
    SubgraphFootprintPlan plan;
    const FuncBitSet sg_mask = sg.member_mask();

    for (int f_idx : sg.func_indices) {
        const FuncNode *node_ptr = dag.node_at(f_idx);
        if (!node_ptr) continue;
        const FuncNode &node = *node_ptr;
        const FuncScheduleSpec *spec = candidate.spec_for(node);
        PerFuncFootprint fp;
        fp.func_idx = f_idx;
        fp.root_host_idx = resolve_root_host_index(f_idx, candidate, dag);
        if (spec) {
            std::tie(fp.tile_x, fp.tile_y) = infer_tile_xy(node, *spec);
            fp.req_box.resize(node.root_bounds.size(), 1);
            for (size_t d = 0; d < node.root_bounds.size(); ++d) {
                fp.req_box[d] = (std::max)(int64_t{1}, node.root_bounds[d].extent_est);
            }
            if (spec->placement == PlacementKind::ComputeRoot) {
                const auto tile_it = std::find_if(spec->stagings.begin(), spec->stagings.end(), [](const StagingSpec &vn) {
                    return vn.kind == StagingKind::SelfWrapRoot && vn.memory_type == MemoryType::Tile &&
                           !vn.anchor_func.empty() && !vn.compute_at_var.empty();
                });
                if (tile_it != spec->stagings.end()) {
                    const FuncId anc_id = dag.find_node_index(tile_it->anchor_func);
                    if (anc_id != kInvalidFuncId) fp.root_host_idx = resolve_root_host_index(anc_id, candidate, dag);
                    fp.req_tx = static_cast<uint64_t>((std::max)(1, tile_it->bx) * (std::max)(1, tile_it->reg_unroll_x) *
                                                      (std::max)(1, tile_it->unroll_outer));
                    fp.req_ty = static_cast<uint64_t>((std::max)(1, tile_it->by) * (std::max)(1, tile_it->reg_unroll_y));
                    if (!fp.req_box.empty()) fp.req_box[0] = static_cast<int64_t>(fp.req_tx);
                    if (fp.req_box.size() >= 2) fp.req_box[1] = static_cast<int64_t>(fp.req_ty);
                    for (size_t d = 2; d < fp.req_box.size(); ++d)
                        fp.req_box[d] = 1;
                } else {
                    fp.req_tx = fp.tile_x;
                    fp.req_ty = fp.tile_y;
                    if (!fp.req_box.empty()) fp.req_box[0] = static_cast<int64_t>(fp.tile_x);
                    if (fp.req_box.size() >= 2) fp.req_box[1] = static_cast<int64_t>(fp.tile_y);
                    if (!spec->stages.empty() && fp.req_box.size() >= 3) {
                        const StageScheduleSpec &st0 = spec->stages[0];
                        std::set<std::string> outer_task_vars;
                        for (const LoopBinding &lb : st0.bindings) {
                            if (lb.annotation == LoopAnnotation::GPUBlock || lb.annotation == LoopAnnotation::Parallel) {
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
                                    fp.req_box[d] = (std::min)(fp.req_box[d], (std::max)(int64_t{1}, effective_split_factor_est(sp, node.root_bounds[d].extent_est)));
                                    break;
                                }
                            }
                        }
                        fp.req_tx = static_cast<uint64_t>((std::max)(int64_t{1}, fp.req_box[0]));
                        if (fp.req_box.size() >= 2) fp.req_ty = static_cast<uint64_t>((std::max)(int64_t{1}, fp.req_box[1]));
                    }
                    plan.root_funcs.push_back(f_idx);
                }
            }
        }
        plan.by_func[f_idx] = std::move(fp);
    }

    for (auto rit = sg.func_indices.rbegin(); rit != sg.func_indices.rend(); ++rit) {
        const int f_idx = *rit;
        const auto fp_it = plan.by_func.find(f_idx);
        const FuncNode *node_ptr = dag.node_at(f_idx);
        const FuncScheduleSpec *spec = node_ptr ? candidate.spec_for(*node_ptr) : nullptr;
        if (fp_it == plan.by_func.end() || !spec) continue;
        PerFuncFootprint &fp = fp_it->second;
        const FuncNode &node = *node_ptr;

        if (spec->placement == PlacementKind::ComputeRoot) {
            fp.recompute_rho = 1.0;
            fp.alloc_bytes = 0;
            continue;
        }

        ConsumerTileDemand demand = accumulate_consumer_tile_demands(node, spec, fp, candidate, dag, sg_mask, plan);
        fp.req_tx = demand.req_tx;
        fp.req_ty = demand.req_ty;
        fp.req_box = std::move(demand.req_box);
        fp.max_cons_span_y = demand.max_span_y;

        if (spec->placement == PlacementKind::ComputeInline) {
            const auto wrap_it = std::find_if(spec->stagings.begin(), spec->stagings.end(),
                                              [](const StagingSpec &vn) { return vn.kind == StagingKind::WrapEdge; });
            if (wrap_it != spec->stagings.end()) {
                fp.recompute_rho = 1.0;
                fp.alloc_bytes = wrap_it->est_bytes;
                fp.active_l1_bytes = wrap_it->est_bytes;
                continue;
            }
            double inline_rho = demand.inline_rho_sum;
            if (trace.trace_succeeded) {
                if (const auto tit = trace.func_summaries.find(node.name);
                    tit != trace.func_summaries.end() && tit->second.empirical_reuse_per_store > 1.0) {
                    inline_rho = (std::max)(inline_rho, tit->second.empirical_reuse_per_store);
                }
            }
            fp.recompute_rho = (std::max)(1.0, inline_rho);
            fp.alloc_bytes = 0;
            fp.active_l1_bytes = 0;
            continue;
        }

        const uint64_t w = dim_extent_u64(node, 0), h = dim_extent_u64(node, 1);
        const int nat_lanes = hw.simd.natural_lanes(primary_type(node));
        const HostTileAnchor host = resolve_host_tile_anchor(fp, candidate, dag, plan);

        const uint64_t base_x = (std::max)(uint64_t{1}, (std::min)(w, host.tx));
        const uint64_t base_y = (std::max)(uint64_t{1}, (std::min)(h, host.ty));
        const double overlap_x =
            (base_x < w) ? static_cast<double>(base_x + (fp.req_tx > base_x ? fp.req_tx - base_x : 0ULL)) / static_cast<double>(base_x) : 1.0;
        const double overlap_y =
            (base_y < h) ? static_cast<double>(base_y + (fp.req_ty > base_y ? fp.req_ty - base_y : 0ULL)) / static_cast<double>(base_y) : 1.0;

        const std::string &alloc_anchor_var =
            (spec->placement == PlacementKind::StoreAtComputeAt) ? spec->store_at_var : spec->compute_at_var;
        const uint64_t eff_extra_ext = effective_unhoisted_extra_extent(node, fp, host, alloc_anchor_var);
        const bool non_monotonic = trace.trace_succeeded && trace.func_summaries.count(node.name) &&
                                   trace.func_summaries.at(node.name).has_non_monotonic_access;

        const FuncNode *anc_node =
            !spec->compute_at_func.empty() ? dag.find_node(spec->compute_at_func) : nullptr;
        populate_nested_footprint(node, *spec, host, anc_node, anc_node ? candidate.spec_for(*anc_node) : nullptr,
                                  eff_extra_ext, overlap_x, overlap_y, non_monotonic, nat_lanes, fp);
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
    if (!visited->insert(consumer_idx).second) return;
    const FuncNode *cnode_ptr = dag.node_at(consumer_idx);
    if (!cnode_ptr) return;
    const FuncNode &cnode = *cnode_ptr;

    detail::for_each_direct_producer_id(dag, cnode, [&](FuncId p_idx) {
        const FuncNode *pnode = dag.node_at(p_idx);
        if (!pnode) return;
        const PropagatedTileBox pbox = propagate_tile_across_edge(
            dag, curr_tx, curr_ty, nullptr, nullptr, cnode, *pnode, summarize_edge(*pnode, cnode));
        if (const FuncScheduleSpec *pspec = candidate.spec_for(*pnode);
            pspec && pspec->placement == PlacementKind::ComputeInline) {
            collect_active_read_leaves(p_idx, pbox.nx, pbox.ny, candidate, dag,
                                       leaf_boxes, external_input_tile_bytes, visited);
        } else {
            auto &box = (*leaf_boxes)[p_idx];
            box.first = (std::max)(box.first, pbox.nx);
            box.second = (std::max)(box.second, pbox.ny);
        }
    });

    if (!cnode.producer_indices.empty() || !cnode.producers.empty() || !cnode.incoming_edges.empty()) return;
    int64_t total_loads = 0;
    for (const auto &st : cnode.stages)
        total_loads += st.ops.loads;
    if (total_loads <= 0) return;

    uint64_t in_bpp = cnode.is_wrapper ? bytes_per_point_u64(cnode) : 0ULL;
    if (!cnode.is_wrapper) {
        for (const auto &arg : dag.inferred_args) {
            if (arg.is_input() && arg.is_buffer()) in_bpp += static_cast<uint64_t>((std::max)(1, arg.type.bytes()));
        }
        if (in_bpp == 0) in_bpp = bytes_per_point_u64(cnode);
    }
    uint64_t extra_ext = 1ULL;
    for (size_t d = 2; d < cnode.root_bounds.size(); ++d) {
        const uint64_t ext = dim_extent_u64(cnode, d);
        if (ext <= 4ULL) extra_ext = saturating_mul_u64(extra_ext, ext);
    }
    *external_input_tile_bytes = saturating_add_u64(
        *external_input_tile_bytes,
        saturating_mul_u64(saturating_mul_u64(saturating_mul_u64(curr_tx, curr_ty), extra_ext), in_bpp));
}

uint64_t estimate_parallel_trips(const FuncNode &node,
                                 const FuncScheduleSpec &spec,
                                 uint64_t tx,
                                 uint64_t ty,
                                 bool is_gpu) {
    const StageScheduleSpec *st0 = find_stage_spec(spec, 0);
    if (!st0) return 1ULL;
    const uint64_t w = dim_extent_u64(node, 0), h = dim_extent_u64(node, 1);
    const uint64_t eff_tx = (std::max)(uint64_t{1}, tx), eff_ty = (std::max)(uint64_t{1}, ty);

    std::unordered_map<std::string, uint64_t> var_extents;
    std::unordered_map<std::string, uint32_t> origin_mask;
    if (const StageAnalysis *sa = find_stage_analysis(node, 0)) {
        for (size_t d = 0; d < sa->pure_dims.size(); ++d) {
            var_extents[sa->pure_dims[d].var] = static_cast<uint64_t>((std::max)(int64_t{1}, sa->pure_dims[d].extent_est));
            origin_mask[sa->pure_dims[d].var] = (d < 32) ? (uint32_t{1} << d) : 0u;
        }
        for (const auto &r : sa->rvars) {
            var_extents[r.var] = static_cast<uint64_t>((std::max)(int64_t{1}, r.extent_est));
            origin_mask[r.var] = 0u;
        }
    }
    if (var_extents.empty()) {
        for (size_t d = 0; d < node.root_bounds.size(); ++d) {
            var_extents[node.root_bounds[d].var] = static_cast<uint64_t>((std::max)(int64_t{1}, node.root_bounds[d].extent_est));
            origin_mask[node.root_bounds[d].var] = (d < 32) ? (uint32_t{1} << d) : 0u;
        }
    }
    for (const BoundExtentSpec &be : spec.bound_extents) {
        if (be.dim_var.empty() || be.extent <= 0) continue;
        if (auto it = var_extents.find(be.dim_var); it != var_extents.end()) {
            const uint64_t ext = static_cast<uint64_t>(be.extent);
            it->second = be.storage_only ? (std::min)(it->second, ext) : ext;
        }
    }

    auto apply_fuse_extent = [&](const FuseDirective &fu) {
        const auto it1 = var_extents.find(fu.var1), it2 = var_extents.find(fu.var2);
        const bool k1 = (it1 != var_extents.end()), k2 = (it2 != var_extents.end());
        const uint32_t m1 = origin_mask.count(fu.var1) ? origin_mask[fu.var1] : 0u;
        const uint32_t m2 = origin_mask.count(fu.var2) ? origin_mask[fu.var2] : 0u;
        if (k1 && k2) {
            var_extents[fu.fused_var] = saturating_mul_u64_half_max(it1->second, it2->second);
            origin_mask[fu.fused_var] = m1 | m2;
        } else if (!k1 && !k2) {
            var_extents[fu.fused_var] = saturating_mul_u64(ceil_div_u64(w, eff_tx), ceil_div_u64(h, eff_ty));
            origin_mask[fu.fused_var] = 0b11u;
        } else {
            const uint64_t known_e = k1 ? it1->second : it2->second;
            const uint32_t known_m = k1 ? m1 : m2;
            const bool is_x = (known_m & 1u) != 0u;
            var_extents[fu.fused_var] = saturating_mul_u64_half_max(known_e, is_x ? ceil_div_u64(h, eff_ty) : ceil_div_u64(w, eff_tx));
            origin_mask[fu.fused_var] = known_m | (is_x ? 2u : 1u);
        }
    };

    std::vector<bool> pre_fused(st0->fuses.size(), false);
    for (size_t fi = 0; fi < st0->fuses.size(); ++fi) {
        const FuseDirective &fu = st0->fuses[fi];
        if (var_extents.count(fu.var1) && var_extents.count(fu.var2) &&
            std::any_of(st0->splits.begin(), st0->splits.end(), [&](const SplitDirective &sp) { return sp.old_var == fu.fused_var; })) {
            apply_fuse_extent(fu);
            pre_fused[fi] = true;
        }
    }
    for (const SplitDirective &sp : st0->splits) {
        const auto eit = var_extents.find(sp.old_var);
        const uint64_t parent_est = (eit != var_extents.end()) ? eit->second : static_cast<uint64_t>((std::max)(1, sp.factor));
        const uint64_t factor = static_cast<uint64_t>(
            effective_split_factor_est(sp, static_cast<int64_t>((std::min<uint64_t>)(parent_est, uint64_t{1} << 60))));
        var_extents[sp.inner_var] = factor;
        var_extents[sp.outer_var] = (std::max)(uint64_t{1}, ceil_div_u64(parent_est, factor));
        const uint32_t m = origin_mask.count(sp.old_var) ? origin_mask[sp.old_var] : 0u;
        origin_mask[sp.inner_var] = origin_mask[sp.outer_var] = m;
    }
    for (size_t fi = 0; fi < st0->fuses.size(); ++fi) {
        if (!pre_fused[fi]) apply_fuse_extent(st0->fuses[fi]);
    }

    const LoopAnnotation target_ann = is_gpu ? LoopAnnotation::GPUBlock : LoopAnnotation::Parallel;
    uint64_t trips = 1ULL;
    bool found = false;
    for (const auto &b : st0->bindings) {
        if (b.annotation != target_ann) continue;
        found = true;
        const auto it = var_extents.find(b.var);
        const uint64_t ext = (it != var_extents.end()) ?
                                 it->second :
                                 ((h > 1ULL && eff_ty < h) ? ceil_div_u64(h, eff_ty) : ceil_div_u64(w, eff_tx));
        trips = saturating_mul_u64(trips, (std::max)(uint64_t{1}, ext));
    }
    return found ? (std::max)(uint64_t{1}, trips) : 1ULL;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
