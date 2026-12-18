// Footprint estimation helpers and thin delegates to `RealizationTree`.

#include "estimates/Footprint.h"

#include "analysis/Dataflow.h"
#include "schedule/RealizationTree.h"
#include "schedule/Simulation.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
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

bool edge_matches_producer(const EdgeFootprint &ef, const FuncNode &producer) {
    return (ef.producer_idx != kInvalidFuncId && producer.topo_index >= 0) ?
               (ef.producer_idx == producer.topo_index) :
               (ef.producer_name == producer.name);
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
    return is_dim_hoisted_outside_spatial_tile(host_node, host_spec, dim_var);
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
    return resolve_enclosing_root_host(dag, candidate, start_idx);
}

SubgraphFootprintPlan compute_subgraph_footprints(const ScheduleTree &candidate,
                                                  const FuncGraphInfo &dag,
                                                  const TraceReport &trace,
                                                  const Subgraph &sg,
                                                  const HardwareProfile &hw) {
    return RealizationTree::compute_footprints(candidate, dag, &trace, sg, hw);
}

void collect_active_read_leaves(int consumer_idx,
                                uint64_t curr_tx,
                                uint64_t curr_ty,
                                const ScheduleTree &candidate,
                                const FuncGraphInfo &dag,
                                std::map<int, std::pair<uint64_t, uint64_t>> *leaf_boxes,
                                uint64_t *external_input_tile_bytes,
                                std::unordered_set<int> *visited) {
    collect_realization_read_leaves(
        consumer_idx, curr_tx, curr_ty, candidate, dag, leaf_boxes, external_input_tile_bytes, visited);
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
