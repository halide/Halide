#include "AnalyticalPruner.h"

#include "ASLog.h"
#include "RuleGenerator.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {
namespace {

uint64_t saturating_mul(uint64_t a, uint64_t b) {
    if (a == 0 || b == 0) {
        return 0;
    }
    if (a > std::numeric_limits<uint64_t>::max() / b) {
        return std::numeric_limits<uint64_t>::max();
    }
    return a * b;
}

uint64_t saturating_add(uint64_t a, uint64_t b) {
    if (a > std::numeric_limits<uint64_t>::max() - b) {
        return std::numeric_limits<uint64_t>::max();
    }
    return a + b;
}

uint64_t ceil_div(uint64_t num, uint64_t den) {
    if (den <= 1) {
        return num;
    }
    return num / den + (num % den != 0 ? 1ULL : 0ULL);
}

uint64_t align_up(uint64_t val, uint64_t modulus) {
    if (modulus <= 1) {
        return val;
    }
    return saturating_mul(ceil_div(val, modulus), modulus);
}

bool is_root_sentinel(const std::string &var_name) {
    return var_name == "root" || var_name == "__root";
}

const Subgraph *resolve_subgraph(const DAGInfo &dag, int subgraph_id, Subgraph *fallback_storage) {
    if (subgraph_id >= 0 && static_cast<size_t>(subgraph_id) < dag.subgraphs.size() &&
        dag.subgraphs[subgraph_id].id == subgraph_id) {
        return &dag.subgraphs[subgraph_id];
    }
    for (const auto &sg : dag.subgraphs) {
        if (sg.id == subgraph_id) {
            return &sg;
        }
    }
    if (subgraph_id >= 0 && static_cast<size_t>(subgraph_id) < dag.subgraphs.size()) {
        return &dag.subgraphs[subgraph_id];
    }
    if (dag.subgraphs.empty() && !dag.nodes.empty() && subgraph_id == 0 && fallback_storage != nullptr) {
        fallback_storage->id = 0;
        fallback_storage->func_indices.clear();
        fallback_storage->root_cut_func_indices.clear();
        fallback_storage->external_producer_indices.clear();
        for (size_t i = 0; i < dag.nodes.size(); ++i) {
            fallback_storage->func_indices.push_back(static_cast<int>(i));
            if (dag.nodes[i].is_output || dag.nodes[i].is_structural_cut) {
                fallback_storage->root_cut_func_indices.push_back(static_cast<int>(i));
            }
        }
        return fallback_storage;
    }
    return nullptr;
}

FuncScheduleSpec *find_spec(ScheduleTree &tree, const FuncNode &node) {
    if (node.topo_index >= 0 &&
        static_cast<size_t>(node.topo_index) < tree.funcs.size() &&
        tree.funcs[node.topo_index].func_name == node.name) {
        return &tree.funcs[node.topo_index];
    }
    return tree.find_func(node.name);
}

const FuncScheduleSpec *find_spec(const ScheduleTree &tree, const FuncNode &node) {
    if (node.topo_index >= 0 &&
        static_cast<size_t>(node.topo_index) < tree.funcs.size() &&
        tree.funcs[node.topo_index].func_name == node.name) {
        return &tree.funcs[node.topo_index];
    }
    return tree.find_func(node.name);
}

Type primary_type(const FuncNode &node) {
    if (!node.output_types.empty()) {
        return node.output_types[0];
    }
    int elem_bits = std::max(1, node.bytes_per_point / std::max(1, node.num_tuple_elements)) * 8;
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
            sum += static_cast<uint64_t>(std::max(1, t.bytes()));
        }
        return std::max<uint64_t>(1, sum);
    }
    return 4ULL;
}

uint64_t dim_extent_u64(const FuncNode &node, size_t dim_idx) {
    if (dim_idx < node.root_bounds.size()) {
        return static_cast<uint64_t>(std::max<int64_t>(1, node.root_bounds[dim_idx].extent_est));
    }
    if (dim_idx == 0 && node.root_bounds.empty()) {
        return static_cast<uint64_t>(std::max<int64_t>(1, node.estimated_root_points));
    }
    return 1ULL;
}

uint64_t extra_dims_extent_u64(const FuncNode &node) {
    uint64_t prod = 1ULL;
    for (size_t d = 2; d < node.root_bounds.size(); ++d) {
        prod = saturating_mul(prod, dim_extent_u64(node, d));
    }
    return prod;
}

uint64_t estimated_root_points_u64(const FuncNode &node) {
    if (node.estimated_root_points > 0) {
        return static_cast<uint64_t>(node.estimated_root_points);
    }
    uint64_t pts = 1ULL;
    for (const auto &b : node.root_bounds) {
        pts = saturating_mul(pts, static_cast<uint64_t>(std::max<int64_t>(1, b.extent_est)));
    }
    return std::max<uint64_t>(1, pts);
}

uint64_t estimated_root_bytes_u64(const FuncNode &node) {
    uint64_t computed = saturating_mul(estimated_root_points_u64(node), bytes_per_point_u64(node));
    if (node.estimated_root_bytes > 0) {
        return std::max<uint64_t>(static_cast<uint64_t>(node.estimated_root_bytes), 1ULL);
    }
    return std::max<uint64_t>(1, computed);
}

bool target_uses_gpu(const Target &target) {
    return target.has_gpu_feature() ||
           target.has_feature(Target::Vulkan) ||
           target.has_feature(Target::WebGPU);
}

bool candidate_uses_gpu(const ScheduleTree &candidate,
                        const Subgraph &sg,
                        const DAGInfo &dag,
                        const Target &target) {
    if (target_uses_gpu(target)) {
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

// Propagates loop extents through StageScheduleSpec splits and fuses so we can
// evaluate exact GPU threadgroup products, unroll factors, and parallel task counts.
std::map<std::string, uint64_t> compute_stage_var_extents(const FuncNode &node,
                                                          const FuncScheduleSpec &spec,
                                                          size_t stage_idx) {
    std::map<std::string, uint64_t> extents;
    if (stage_idx < node.stages.size()) {
        const StageAnalysis &sa = node.stages[stage_idx];
        for (const auto &d : sa.pure_dims) {
            extents[d.var] = static_cast<uint64_t>(std::max<int64_t>(1, d.extent_est));
        }
        for (const auto &r : sa.rvars) {
            extents[r.var] = static_cast<uint64_t>(std::max<int64_t>(1, r.extent_est));
        }
    }
    if (extents.empty()) {
        for (const auto &d : node.root_bounds) {
            extents[d.var] = static_cast<uint64_t>(std::max<int64_t>(1, d.extent_est));
        }
    }

    if (stage_idx < spec.stages.size()) {
        const StageScheduleSpec &ss = spec.stages[stage_idx];
        for (const auto &sp : ss.splits) {
            uint64_t factor = static_cast<uint64_t>(std::max(1, sp.factor));
            auto it = extents.find(sp.old_var);
            uint64_t parent_ext = (it != extents.end()) ? it->second : factor;
            uint64_t outer_ext = ceil_div(parent_ext, factor);
            extents[sp.inner_var] = factor;
            extents[sp.outer_var] = std::max<uint64_t>(1, outer_ext);
        }
        for (const auto &fu : ss.fuses) {
            uint64_t e1 = extents.count(fu.var1) ? extents[fu.var1] : 1ULL;
            uint64_t e2 = extents.count(fu.var2) ? extents[fu.var2] : 1ULL;
            extents[fu.fused_var] = saturating_mul(e1, e2);
        }
    }
    return extents;
}

// Infers effective spatial tile (Tx, Ty) in points along dim 0 and dim 1.
std::pair<uint64_t, uint64_t> infer_tile_xy(const FuncNode &node, const FuncScheduleSpec &spec) {
    const uint64_t w = dim_extent_u64(node, 0);
    const uint64_t h = dim_extent_u64(node, 1);

    uint64_t tx = static_cast<uint64_t>(std::max(1, spec.tile_x));
    uint64_t ty = static_cast<uint64_t>(std::max(1, spec.tile_y));

    if (!spec.stages.empty()) {
        const StageScheduleSpec &s0 = spec.stages[0];
        const std::string x_var = !node.root_bounds.empty() ? node.root_bounds[0].var : "";
        const std::string y_var = node.root_bounds.size() >= 2 ? node.root_bounds[1].var : "";

        if (tx <= 1 && !x_var.empty()) {
            for (const auto &sp : s0.splits) {
                if (!sp.is_rvar && sp.old_var == x_var && sp.factor > 1) {
                    tx = std::max<uint64_t>(tx, static_cast<uint64_t>(sp.factor));
                    break;
                }
            }
        }
        if (ty <= 1 && !y_var.empty()) {
            for (const auto &sp : s0.splits) {
                if (!sp.is_rvar && sp.old_var == y_var && sp.factor > 1) {
                    ty = std::max<uint64_t>(ty, static_cast<uint64_t>(sp.factor));
                    break;
                }
            }
        }
    }

    tx = std::min<uint64_t>(w, std::max<uint64_t>(1, tx));
    ty = std::min<uint64_t>(h, std::max<uint64_t>(1, ty));
    return {tx, ty};
}

// Checks whether an X-tile outer loop sits outside `store_at_var` in `host_spec`.
// When true, a StoreAtComputeAt producer buffer only spans `host_tx` (+ halo) along X;
// when false, the ring buffer spans the full scanline width `W` along X.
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

        // Collect outer X split/fused var names.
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
            for (int i = store_pos; i < static_cast<int>(rv.size()); ++i) {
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
    return host_tx > static_cast<uint64_t>(std::max(1, natural_lanes * 2));
}

struct EdgeSpanInfo {
    uint64_t span_x = 1;
    uint64_t span_y = 1;
    uint64_t decim = 1;
    bool is_downsample = false;
    bool is_upsample = false;
    bool has_gather = false;
    bool is_pointwise = true;
    bool is_separable = false;
};

EdgeSpanInfo summarize_edge(const FuncNode &producer, const FuncNode &consumer) {
    EdgeSpanInfo info;
    bool found = false;
    for (const auto &e : consumer.incoming_edges) {
        if (e.producer_name != producer.name) {
            continue;
        }
        uint64_t sx = (!e.stencil_span_per_dim.empty() && e.stencil_span_per_dim[0] > 0) ?
                          static_cast<uint64_t>(e.stencil_span_per_dim[0]) :
                          1ULL;
        uint64_t sy = (e.stencil_span_per_dim.size() >= 2 && e.stencil_span_per_dim[1] > 0) ?
                          static_cast<uint64_t>(e.stencil_span_per_dim[1]) :
                          1ULL;
        if (!found) {
            info.span_x = sx;
            info.span_y = sy;
            info.decim = static_cast<uint64_t>(std::max(1, e.decimation_factor));
            info.is_downsample = e.is_downsample;
            info.is_upsample = e.is_upsample;
            info.has_gather = e.has_data_dependent_gather;
            info.is_pointwise = e.is_pointwise && sx == 1 && sy == 1 && !e.has_data_dependent_gather;
            info.is_separable = e.is_separable_x || e.is_separable_y;
            found = true;
        } else {
            info.span_x = std::max(info.span_x, sx);
            info.span_y = std::max(info.span_y, sy);
            info.decim = std::max(info.decim, static_cast<uint64_t>(std::max(1, e.decimation_factor)));
            info.is_downsample = info.is_downsample || e.is_downsample;
            info.is_upsample = info.is_upsample || e.is_upsample;
            info.has_gather = info.has_gather || e.has_data_dependent_gather;
            info.is_pointwise = info.is_pointwise && e.is_pointwise && sx == 1 && sy == 1;
            info.is_separable = info.is_separable && (e.is_separable_x || e.is_separable_y);
        }
    }
    return info;
}

std::pair<uint64_t, uint64_t> propagate_tile_across_edge(uint64_t cons_tx,
                                                         uint64_t cons_ty,
                                                         const FuncNode &prod_node,
                                                         const EdgeSpanInfo &edge) {
    const uint64_t w_p = dim_extent_u64(prod_node, 0);
    const uint64_t h_p = dim_extent_u64(prod_node, 1);
    if (edge.has_gather) {
        return {w_p, h_p};
    }

    uint64_t need_x = cons_tx;
    uint64_t need_y = cons_ty;
    if (edge.is_downsample && edge.decim > 1) {
        need_x = saturating_mul(cons_tx, edge.decim);
        need_y = saturating_mul(cons_ty, edge.decim);
    } else if (edge.is_upsample && edge.decim > 1) {
        need_x = ceil_div(cons_tx, edge.decim);
        need_y = ceil_div(cons_ty, edge.decim);
    }

    need_x = std::min<uint64_t>(w_p, saturating_add(need_x, edge.span_x - 1));
    need_y = std::min<uint64_t>(h_p, saturating_add(need_y, edge.span_y - 1));
    return {std::max<uint64_t>(1, need_x), std::max<uint64_t>(1, need_y)};
}

struct PerFuncFootprint {
    int func_idx = -1;
    int root_host_idx = -1;  // Enclosing ComputeRoot Func index (self if ComputeRoot)
    uint64_t tile_x = 1;
    uint64_t tile_y = 1;
    uint64_t req_tx = 1;           // Required producer tile width per host tile
    uint64_t req_ty = 1;           // Required producer tile height per host tile
    uint64_t max_cons_span_y = 1;  // Immediate stencil height demanded by consumers
    uint64_t alloc_bytes = 0;      // Per-thread allocated tile/ring-buffer bytes (ComputeAt/StoreAt)
    uint64_t active_l1_bytes = 0;  // Active inner-site bytes for this Func
    double recompute_rho = 1.0;    // Dynamic recompute multiplier (>= 1.0)
};

struct SubgraphFootprintPlan {
    std::map<int, PerFuncFootprint> by_func;
    std::vector<int> root_funcs;
};

int resolve_root_host_index(int start_idx,
                            const ScheduleTree &candidate,
                            const DAGInfo &dag) {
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
        std::string target_name = !spec->compute_at_func.empty() ?
                                      spec->compute_at_func :
                                      (!spec->store_at_func.empty() ?
                                           spec->store_at_func :
                                           (!node.consumers.empty() ? node.consumers[0] : ""));
        if (target_name.empty()) {
            return curr;
        }
        auto it = dag.name_to_index.find(target_name);
        if (it == dag.name_to_index.end() || it->second == curr) {
            return curr;
        }
        curr = it->second;
    }
    return start_idx;
}

// Computes how many times a lower-dimensional (e.g., 2D Bayer/luminance) producer is
// redundantly evaluated across a 3D consumer's channel axis when the channel axis (or a
// fused parallel loop containing it) sits at or outside `anchor_var`.
double compute_outer_channel_recompute(const FuncNode &host_node,
                                       const FuncScheduleSpec &host_spec,
                                       const std::string &anchor_var) {
    if (host_node.root_bounds.size() < 3 || host_spec.stages.empty()) {
        return 1.0;
    }
    const uint64_t c_ext = dim_extent_u64(host_node, 2);
    if (c_ext < 2 || c_ext > 4) {
        return 1.0;
    }
    const std::string &c_var = host_node.root_bounds[2].var;
    const StageScheduleSpec &s0 = host_spec.stages[0];
    const auto var_extents = compute_stage_var_extents(host_node, host_spec, 0);

    std::unordered_map<std::string, uint64_t> c_factor_in_var;
    c_factor_in_var[c_var] = c_ext;
    for (const auto &sp : s0.splits) {
        auto it = c_factor_in_var.find(sp.old_var);
        if (it != c_factor_in_var.end()) {
            const uint64_t f = static_cast<uint64_t>(std::max(1, sp.factor));
            const uint64_t parent = it->second;
            c_factor_in_var.erase(it);
            c_factor_in_var[sp.inner_var] = std::min(parent, f);
            c_factor_in_var[sp.outer_var] = ceil_div(parent, f);
        }
    }
    for (const auto &fu : s0.fuses) {
        uint64_t f1 = c_factor_in_var.count(fu.var1) ? c_factor_in_var[fu.var1] : 1ULL;
        uint64_t f2 = c_factor_in_var.count(fu.var2) ? c_factor_in_var[fu.var2] : 1ULL;
        if (f1 > 1 || f2 > 1) {
            // Keep pre-fuse var names (`fu.var1`, `fu.var2`) in `c_factor_in_var` because
            // `s0.reorder_vars` lists the pre-fuse variable names!
            c_factor_in_var[fu.fused_var] = saturating_mul(f1, f2);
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
        auto cit = c_factor_in_var.find(rv[i]);
        if (cit != c_factor_in_var.end() && cit->second > 1) {
            prod = saturating_mul(prod, cit->second);
        }
    }
    (void)var_extents;
    return static_cast<double>(std::max<uint64_t>(1ULL, prod));
}

// Propagates tile halos, sliding-window ring buffer sizes, and recompute multipliers
// in reverse topological order (consumers -> producers) across `sg`.
SubgraphFootprintPlan compute_subgraph_footprints(const ScheduleTree &candidate,
                                                  const DAGInfo &dag,
                                                  const TraceReport &trace,
                                                  const Subgraph &sg,
                                                  const HardwareProfile &hw) {
    SubgraphFootprintPlan plan;
    std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());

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
            auto [tx, ty] = infer_tile_xy(node, *spec);
            fp.tile_x = tx;
            fp.tile_y = ty;
            if (spec->placement == PlacementKind::ComputeRoot) {
                fp.req_tx = tx;
                fp.req_ty = ty;
                plan.root_funcs.push_back(f_idx);
            }
        }
        plan.by_func[f_idx] = fp;
    }

    // Reverse topological pass: consumers appear after producers in `sg.func_indices`.
    for (auto rit = sg.func_indices.rbegin(); rit != sg.func_indices.rend(); ++rit) {
        const int f_idx = *rit;
        auto fp_it = plan.by_func.find(f_idx);
        if (fp_it == plan.by_func.end()) {
            continue;
        }
        PerFuncFootprint &fp = fp_it->second;
        const FuncNode &node = dag.nodes[f_idx];
        const FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }

        const uint64_t w = dim_extent_u64(node, 0);
        const uint64_t h = dim_extent_u64(node, 1);
        const uint64_t extra_ext = extra_dims_extent_u64(node);
        const uint64_t bpp = bytes_per_point_u64(node);
        const int nat_lanes = hw.simd.natural_lanes(primary_type(node));

        if (spec->placement == PlacementKind::ComputeRoot) {
            fp.recompute_rho = 1.0;
            fp.alloc_bytes = 0;
            continue;
        }

        // Gather requirements from all consumers in the subgraph.
        uint64_t max_need_x = 0;
        uint64_t max_need_y = 0;
        uint64_t max_span_y = 1;
        double inline_rho_sum = 0.0;
        int matched_consumers = 0;

        for (const std::string &cons_name : node.consumers) {
            auto cit = dag.name_to_index.find(cons_name);
            if (cit == dag.name_to_index.end() || !sg_set.count(cit->second)) {
                continue;
            }
            const int c_idx = cit->second;
            const FuncNode &cons_node = dag.nodes[c_idx];
            const PerFuncFootprint &cons_fp = plan.by_func[c_idx];
            const EdgeSpanInfo edge = summarize_edge(node, cons_node);

            max_span_y = std::max(max_span_y, edge.span_y);
            uint64_t base_cx = cons_fp.req_tx > 0 ? cons_fp.req_tx : cons_fp.tile_x;
            uint64_t base_cy = cons_fp.req_ty > 0 ? cons_fp.req_ty : cons_fp.tile_y;
            auto [nx, ny] = propagate_tile_across_edge(base_cx, base_cy, node, edge);
            max_need_x = std::max(max_need_x, nx);
            max_need_y = std::max(max_need_y, ny);

            double taps = 1.0;
            if (!edge.is_pointwise) {
                if (edge.is_separable) {
                    taps = static_cast<double>(edge.span_x + edge.span_y - 1);
                } else {
                    taps = static_cast<double>(saturating_mul(edge.span_x, edge.span_y));
                }
            }
            double pts_ratio = static_cast<double>(estimated_root_points_u64(cons_node)) /
                               static_cast<double>(std::max<uint64_t>(1, estimated_root_points_u64(node)));
            inline_rho_sum += cons_fp.recompute_rho * taps * pts_ratio;
            ++matched_consumers;
        }

        fp.max_cons_span_y = max_span_y;

        // Fallback when consumer metadata is external or synthetic.
        if (matched_consumers == 0) {
            uint64_t host_tx = fp.tile_x;
            uint64_t host_ty = fp.tile_y;
            if (fp.root_host_idx >= 0 && static_cast<size_t>(fp.root_host_idx) < dag.nodes.size()) {
                const FuncNode &hnode = dag.nodes[fp.root_host_idx];
                if (const FuncScheduleSpec *hspec = find_spec(candidate, hnode)) {
                    auto [htx, hty] = infer_tile_xy(hnode, *hspec);
                    host_tx = std::max(host_tx, htx);
                    host_ty = std::max(host_ty, hty);
                }
            }
            max_need_x = std::min(w, host_tx);
            max_need_y = std::min(h, host_ty);
            inline_rho_sum = 1.0;
        }

        fp.req_tx = std::max<uint64_t>(1, std::min(w, max_need_x));
        fp.req_ty = std::max<uint64_t>(1, std::min(h, max_need_y));

        if (spec->placement == PlacementKind::ComputeInline) {
            if (trace.trace_succeeded) {
                auto tit = trace.func_summaries.find(node.name);
                if (tit != trace.func_summaries.end() && tit->second.empirical_reuse_per_store > 1.0) {
                    inline_rho_sum = std::max(inline_rho_sum, tit->second.empirical_reuse_per_store);
                }
            }
            fp.recompute_rho = std::max(1.0, inline_rho_sum);
            fp.alloc_bytes = 0;
            fp.active_l1_bytes = 0;
            continue;
        }

        // ComputeAt or StoreAtComputeAt: resolve host anchor tile & recompute overlap.
        double host_rho = 1.0;
        uint64_t host_tx = fp.tile_x;
        uint64_t host_ty = fp.tile_y;
        const FuncNode *host_node = nullptr;
        const FuncScheduleSpec *host_spec = nullptr;
        if (fp.root_host_idx >= 0 && static_cast<size_t>(fp.root_host_idx) < dag.nodes.size()) {
            host_node = &dag.nodes[fp.root_host_idx];
            host_spec = find_spec(candidate, *host_node);
            if (plan.by_func.count(fp.root_host_idx)) {
                host_rho = plan.by_func[fp.root_host_idx].recompute_rho;
                host_tx = plan.by_func[fp.root_host_idx].tile_x;
                host_ty = plan.by_func[fp.root_host_idx].tile_y;
            } else if (host_spec) {
                auto [htx, hty] = infer_tile_xy(*host_node, *host_spec);
                host_tx = htx;
                host_ty = hty;
            }
        }

        const uint64_t base_x = std::max<uint64_t>(1, std::min(w, host_tx));
        const uint64_t base_y = std::max<uint64_t>(1, std::min(h, host_ty));
        const uint64_t halo_x = fp.req_tx > base_x ? (fp.req_tx - base_x) : 0ULL;
        const uint64_t halo_y = fp.req_ty > base_y ? (fp.req_ty - base_y) : 0ULL;

        const double overlap_x = (base_x < w) ?
                                     static_cast<double>(base_x + halo_x) / static_cast<double>(base_x) :
                                     1.0;
        double overlap_y = (base_y < h) ?
                               static_cast<double>(base_y + halo_y) / static_cast<double>(base_y) :
                               1.0;

        bool non_monotonic = false;
        if (trace.trace_succeeded) {
            auto tit = trace.func_summaries.find(node.name);
            if (tit != trace.func_summaries.end()) {
                non_monotonic = tit->second.has_non_monotonic_access;
            }
        }

        if (spec->placement == PlacementKind::StoreAtComputeAt) {
            // Sliding window reuses rows within each strip, paying cold-start apron only once per outer
            // `store_at` strip (`overlap_y = (host_ty + cum_halo_y) / host_ty`, or `1.0` if `store_root`).
            if (!non_monotonic && is_root_sentinel(spec->store_at_var)) {
                overlap_y = 1.0;
            }

            double eff_overlap_x = overlap_x;
            uint64_t alloc_x = fp.req_tx;
            if (host_node && host_spec &&
                !is_x_tiled_outside_store_var(*host_node, *host_spec, spec->store_at_var, host_tx, nat_lanes)) {
                alloc_x = w;
                eff_overlap_x = 1.0;  // Full-scanline sliding window has zero X tile-seam recompute.
            }
            if (spec->align_modulus > 1) {
                alloc_x = align_up(alloc_x, static_cast<uint64_t>(spec->align_modulus));
            }

            uint64_t alloc_y = fp.req_ty;
            if (spec->fold_storage.has_value() && spec->fold_storage->factor > 0) {
                alloc_y = std::min<uint64_t>(alloc_y, static_cast<uint64_t>(spec->fold_storage->factor));
            } else if (is_root_sentinel(spec->store_at_var)) {
                alloc_y = h;
            } else if (!non_monotonic) {
                // Halide's automatic StorageFolding pass folds monotonic StoreAtComputeAt line buffers
                // into circular ring buffers of height next_pow2(span_y + 1).
                uint64_t auto_fold_rows = 1ULL;
                while (auto_fold_rows < std::max<uint64_t>(2ULL, max_span_y + 1ULL) && auto_fold_rows < 64ULL) {
                    auto_fold_rows <<= 1;
                }
                alloc_y = std::min<uint64_t>(alloc_y, auto_fold_rows);
            }

            // Account for outer channel-loop recomputation if a 2D producer is computed inside a 3D
            // consumer whose channel loop sits outside `compute_at_var`!
            double channel_recompute = 1.0;
            if (host_node && host_spec && host_node->root_bounds.size() >= 3 &&
                node.root_bounds.size() < host_node->root_bounds.size()) {
                channel_recompute = compute_outer_channel_recompute(*host_node, *host_spec, spec->compute_at_var);
            }

            const uint64_t row_bytes = saturating_mul(saturating_mul(alloc_x, extra_ext), bpp);
            fp.alloc_bytes = saturating_mul(row_bytes, std::max<uint64_t>(1, alloc_y));

            // At the inner compute_at scanline step, only `max_cons_span_y` rows of width `req_tx`
            // are actively read/written in L1D.
            const uint64_t active_rows = std::min<uint64_t>(std::max<uint64_t>(1, alloc_y),
                                                            std::max<uint64_t>(1, max_span_y));
            const uint64_t active_x = spec->align_modulus > 1 ?
                                          align_up(fp.req_tx, static_cast<uint64_t>(spec->align_modulus)) :
                                          fp.req_tx;
            fp.active_l1_bytes = saturating_mul(
                saturating_mul(saturating_mul(active_x, active_rows), extra_ext), bpp);
            fp.recompute_rho = std::max(1.0, host_rho * eff_overlap_x * overlap_y * channel_recompute);
        } else {
            // PlacementKind::ComputeAt
            double eff_overlap_x = overlap_x;
            if (host_node && host_spec &&
                !is_x_tiled_outside_store_var(*host_node, *host_spec, spec->compute_at_var, host_tx, nat_lanes)) {
                eff_overlap_x = 1.0;
            }
            double channel_recompute = 1.0;
            if (host_node && host_spec && host_node->root_bounds.size() >= 3 &&
                node.root_bounds.size() < host_node->root_bounds.size()) {
                channel_recompute = compute_outer_channel_recompute(*host_node, *host_spec, spec->compute_at_var);
            }
            uint64_t alloc_x = fp.req_tx;
            if (spec->align_modulus > 1) {
                alloc_x = align_up(alloc_x, static_cast<uint64_t>(spec->align_modulus));
            }
            uint64_t alloc_y = fp.req_ty;
            if (spec->fold_storage.has_value() && spec->fold_storage->factor > 0) {
                alloc_y = std::min<uint64_t>(alloc_y, static_cast<uint64_t>(spec->fold_storage->factor));
            }
            fp.alloc_bytes = saturating_mul(
                saturating_mul(saturating_mul(alloc_x, alloc_y), extra_ext), bpp);
            if (!node.is_output) {
                fp.alloc_bytes = std::min<uint64_t>(fp.alloc_bytes,
                                                    saturating_mul(estimated_root_bytes_u64(node), 2ULL));
            }
            fp.active_l1_bytes = fp.alloc_bytes;
            fp.recompute_rho = std::max(1.0, host_rho * eff_overlap_x * overlap_y * channel_recompute);
        }
    }

    return plan;
}

// Collects the non-inlined leaf input footprints read at `consumer_idx`'s inner loop,
// walking transitively through any `ComputeInline` producers.
void collect_active_read_leaves(int consumer_idx,
                                uint64_t curr_tx,
                                uint64_t curr_ty,
                                const ScheduleTree &candidate,
                                const DAGInfo &dag,
                                std::map<int, std::pair<uint64_t, uint64_t>> *leaf_boxes,
                                uint64_t *external_input_tile_bytes,
                                std::unordered_set<int> *visited) {
    if (!visited->insert(consumer_idx).second) {
        return;
    }
    const FuncNode &cnode = dag.nodes[consumer_idx];
    bool has_func_inputs = !cnode.producers.empty() || !cnode.incoming_edges.empty();

    for (const std::string &pname : cnode.producers) {
        auto pit = dag.name_to_index.find(pname);
        if (pit == dag.name_to_index.end()) {
            continue;
        }
        const int p_idx = pit->second;
        const FuncNode &pnode = dag.nodes[p_idx];
        const EdgeSpanInfo edge = summarize_edge(pnode, cnode);
        auto [need_x, need_y] = propagate_tile_across_edge(curr_tx, curr_ty, pnode, edge);

        const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
        if (pspec && pspec->placement == PlacementKind::ComputeInline) {
            collect_active_read_leaves(p_idx, need_x, need_y, candidate, dag,
                                       leaf_boxes, external_input_tile_bytes, visited);
        } else {
            auto &box = (*leaf_boxes)[p_idx];
            box.first = std::max(box.first, need_x);
            box.second = std::max(box.second, need_y);
        }
    }

    // Account for external ImageParam / Buffer loads on stages without Func producers.
    if (!has_func_inputs) {
        int64_t total_loads = 0;
        for (const auto &st : cnode.stages) {
            total_loads += st.ops.loads;
        }
        if (total_loads > 0) {
            uint64_t in_bpp = 0;
            uint64_t in_extra = extra_dims_extent_u64(cnode);
            for (const auto &arg : dag.inferred_args) {
                if (arg.is_input() && arg.is_buffer()) {
                    in_bpp += static_cast<uint64_t>(std::max(1, arg.type.bytes()));
                }
            }
            if (in_bpp == 0) {
                in_bpp = bytes_per_point_u64(cnode);
            }
            uint64_t ext_bytes = saturating_mul(
                saturating_mul(saturating_mul(curr_tx, curr_ty), in_extra), in_bpp);
            *external_input_tile_bytes = saturating_add(*external_input_tile_bytes, ext_bytes);
        }
    }
}

uint64_t compute_root_inner_l1_bytes(int root_idx,
                                     uint64_t eval_tx,
                                     uint64_t eval_ty,
                                     const ScheduleTree &candidate,
                                     const DAGInfo &dag,
                                     const Subgraph &sg,
                                     const SubgraphFootprintPlan &plan) {
    const FuncNode &rnode = dag.nodes[root_idx];
    const uint64_t out_bytes = saturating_mul(
        saturating_mul(saturating_mul(eval_tx, eval_ty), extra_dims_extent_u64(rnode)),
        bytes_per_point_u64(rnode));

    std::map<int, std::pair<uint64_t, uint64_t>> leaf_boxes;
    uint64_t ext_in_bytes = 0;
    std::unordered_set<int> visited;
    collect_active_read_leaves(root_idx, eval_tx, eval_ty, candidate, dag,
                               &leaf_boxes, &ext_in_bytes, &visited);

    uint64_t total_l1 = saturating_add(out_bytes, ext_in_bytes);

    std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    std::unordered_set<int> counted_producers;

    // Add direct non-inlined input footprints read by `root_idx`.
    for (const auto &[p_idx, box] : leaf_boxes) {
        const FuncNode &pnode = dag.nodes[p_idx];
        const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
        if (sg_set.count(p_idx) && pspec && pspec->placement == PlacementKind::StoreAtComputeAt &&
            plan.by_func.count(p_idx)) {
            total_l1 = saturating_add(total_l1, plan.by_func.at(p_idx).active_l1_bytes);
            counted_producers.insert(p_idx);
        } else {
            uint64_t p_bytes = saturating_mul(
                saturating_mul(saturating_mul(box.first, box.second), extra_dims_extent_u64(pnode)),
                bytes_per_point_u64(pnode));
            p_bytes = std::min<uint64_t>(p_bytes, estimated_root_bytes_u64(pnode));
            total_l1 = saturating_add(total_l1, p_bytes);
            counted_producers.insert(p_idx);
        }
    }

    // Also include any transitive `ComputeAt` tile buffers materialized inside this tile loop.
    for (int f_idx : sg.func_indices) {
        if (f_idx == root_idx || counted_producers.count(f_idx) || !plan.by_func.count(f_idx)) {
            continue;
        }
        const PerFuncFootprint &pfp = plan.by_func.at(f_idx);
        if (pfp.root_host_idx != root_idx) {
            continue;
        }
        const FuncScheduleSpec *pspec = find_spec(candidate, dag.nodes[f_idx]);
        if (pspec && pspec->placement == PlacementKind::ComputeAt) {
            total_l1 = saturating_add(total_l1, pfp.active_l1_bytes);
        }
    }

    return total_l1;
}

// ============================================================================
// Equation 1: L1D (CPU) / Shared-Memory & Threadgroup (GPU) Inner Working-Set Cap
//   CPU: WorkingSet_L1(Tx, Ty) <= 0.75 * l1d_bytes_per_core (bytes),
//        with single-row soft grace when Ty == 1 for irreducible scanline footprints.
//   GPU: sum_{P in GPUShared} SharedBytes(P) <= threadgroup_memory_bytes (bytes),
//        and prod_{t in GPUThread} extent(t) <= max_threads_per_threadgroup (threads).
// ============================================================================
bool evaluate_rule1_l1_and_gpu_shared(ScheduleTree &candidate,
                                      const DAGInfo &dag,
                                      const Subgraph &sg,
                                      const SubgraphFootprintPlan &plan,
                                      const HardwareProfile &hw,
                                      bool is_gpu,
                                      std::string *reject_reason,
                                      const PrunerTuningConfig &ptune = PrunerTuningConfig{}) {
    if (is_gpu) {
        const uint64_t shared_limit = hw.gpu.threadgroup_memory_bytes > 0 ?
                                          hw.gpu.threadgroup_memory_bytes :
                                          49152ULL;
        const uint64_t max_threads = static_cast<uint64_t>(
            hw.gpu.max_threads_per_threadgroup > 0 ? hw.gpu.max_threads_per_threadgroup : 1024);

        std::map<int, uint64_t> shared_bytes_per_kernel;

        for (int f_idx : sg.func_indices) {
            const FuncNode &node = dag.nodes[f_idx];
            FuncScheduleSpec *spec = find_spec(candidate, node);
            if (!spec) {
                continue;
            }
            const PerFuncFootprint &fp = plan.by_func.at(f_idx);

            // Check GPUThread product on every stage of every non-inlined Func.
            if (spec->placement != PlacementKind::ComputeInline) {
                size_t num_stages = std::max<size_t>(1, spec->stages.size());
                for (size_t s = 0; s < num_stages; ++s) {
                    auto var_extents = compute_stage_var_extents(node, *spec, s);
                    uint64_t threads_product = 1ULL;
                    bool has_thread_binding = false;
                    if (s < spec->stages.size()) {
                        for (const auto &b : spec->stages[s].bindings) {
                            if (b.annotation == LoopAnnotation::GPUThread ||
                                b.annotation == LoopAnnotation::GPULane) {
                                has_thread_binding = true;
                                uint64_t ext = 1ULL;
                                auto it = var_extents.find(b.var);
                                if (it != var_extents.end()) {
                                    ext = it->second;
                                } else if (b.var.find('x') != std::string::npos) {
                                    ext = fp.tile_x;
                                } else if (b.var.find('y') != std::string::npos) {
                                    ext = fp.tile_y;
                                }
                                threads_product = saturating_mul(threads_product, std::max<uint64_t>(1, ext));
                            }
                        }
                    }
                    if (has_thread_binding && threads_product > max_threads) {
                        std::ostringstream oss;
                        oss << "Rule 1 (GPU threads): Func '" << node.name
                            << "' stage " << s << " requires " << threads_product
                            << " threads/block > max_threads_per_threadgroup (" << max_threads << ")";
                        *reject_reason = oss.str();
                        return false;
                    }
                }
            }

            if (spec->memory_type == MemoryType::GPUShared &&
                spec->placement != PlacementKind::ComputeInline) {
                uint64_t shmem = fp.alloc_bytes > 0 ?
                                     fp.alloc_bytes :
                                     saturating_mul(saturating_mul(fp.req_tx, fp.req_ty),
                                                    saturating_mul(extra_dims_extent_u64(node),
                                                                   bytes_per_point_u64(node)));
                spec->est_l1_bytes = shmem;
                shared_bytes_per_kernel[fp.root_host_idx] = saturating_add(
                    shared_bytes_per_kernel[fp.root_host_idx], shmem);
            } else if (spec->placement == PlacementKind::ComputeRoot) {
                spec->est_l1_bytes = compute_root_inner_l1_bytes(
                    f_idx, fp.tile_x, fp.tile_y, candidate, dag, sg, plan);
            } else {
                spec->est_l1_bytes = fp.active_l1_bytes;
            }
        }

        for (const auto &[kernel_idx, total_shared] : shared_bytes_per_kernel) {
            if (total_shared > shared_limit) {
                std::string kname = (kernel_idx >= 0 && static_cast<size_t>(kernel_idx) < dag.nodes.size()) ?
                                        dag.nodes[kernel_idx].name :
                                        "subgraph";
                std::ostringstream oss;
                oss << "Rule 1 (GPU shared memory): kernel '" << kname
                    << "' uses " << total_shared << " B > threadgroup_memory_bytes ("
                    << shared_limit << " B)";
                *reject_reason = oss.str();
                return false;
            }
        }
        return true;
    }

    // CPU L1D working-set check: WorkingSet_L1(Tx, Ty) <= l1d_utilization_cap * l1d_bytes_per_core.
    const uint64_t l1d_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                   hw.cache_hierarchy.l1d_bytes_per_core :
                                   32768ULL;
    const uint64_t l1d_budget = static_cast<uint64_t>(ptune.l1d_utilization_cap * static_cast<double>(l1d_bytes));
    const uint64_t stack_limit = std::min<uint64_t>(l1d_budget, 32768ULL);

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);

        if (spec->placement == PlacementKind::ComputeInline) {
            spec->est_l1_bytes = 0;
            continue;
        }

        if (spec->placement == PlacementKind::ComputeAt ||
            spec->placement == PlacementKind::StoreAtComputeAt) {
            spec->est_l1_bytes = fp.active_l1_bytes;

            if (spec->memory_type == MemoryType::Stack && fp.alloc_bytes > stack_limit) {
                std::ostringstream oss;
                oss << "Rule 1 (Stack/L1D cap): Func '" << node.name
                    << "' Stack allocation " << fp.alloc_bytes << " B exceeds " << stack_limit << " B";
                *reject_reason = oss.str();
                return false;
            }

            // Check producer's own L1D working set when materialized as a 2D tile (`ComputeAt`).
            if (spec->placement == PlacementKind::ComputeAt && fp.req_ty > 1 &&
                fp.active_l1_bytes > l1d_budget) {
                std::ostringstream oss;
                oss << "Rule 1 (CPU L1D cap): ComputeAt tile for '" << node.name
                    << "' requires " << fp.active_l1_bytes << " B > 0.75 * L1D ("
                    << l1d_budget << " B)";
                *reject_reason = oss.str();
                return false;
            }
            continue;
        }

        // PlacementKind::ComputeRoot on CPU: inner SIMD loop holds `inner_eval_ty` unrolled rows
        // in L1D (1 scanline when `yi` is serial, while outer `StoreAt` ring buffers sit in L2).
        uint64_t inner_eval_ty = 1ULL;
        if (!spec->stages.empty()) {
            for (const auto &b : spec->stages[0].bindings) {
                if (b.annotation == LoopAnnotation::Unroll && b.var.find("yi") != std::string::npos) {
                    inner_eval_ty = std::min<uint64_t>(fp.tile_y, 8ULL);
                    break;
                }
            }
        }
        const uint64_t nat_lanes_root = static_cast<uint64_t>(
            std::max(1, hw.simd.natural_lanes(primary_type(node))));
        const uint64_t inner_eval_tx = std::min<uint64_t>(fp.tile_x, nat_lanes_root * 4ULL);
        const uint64_t ws_l1 = compute_root_inner_l1_bytes(
            f_idx, std::max<uint64_t>(1, inner_eval_tx), inner_eval_ty, candidate, dag, sg, plan);
        spec->est_l1_bytes = ws_l1;

        uint64_t effective_l1_limit = l1d_budget;
        if (inner_eval_ty == 1) {
            // Soft grace for irreducible single-row footprints when Ty == 1 so wide
            // scanlines or wide horizontal stencils are not falsely rejected.
            const uint64_t min_tx = std::min<uint64_t>(inner_eval_tx, nat_lanes_root * 2ULL);
            const uint64_t min_row_ws = compute_root_inner_l1_bytes(
                f_idx, std::max<uint64_t>(1, min_tx), 1ULL, candidate, dag, sg, plan);
            effective_l1_limit = std::max<uint64_t>(l1d_budget,
                                                    saturating_add(min_row_ws, l1d_bytes / 2ULL));
        }

        if (ws_l1 > effective_l1_limit) {
            std::ostringstream oss;
            oss << "Rule 1 (CPU L1D cap): root loop '" << node.name
                << "' tile (" << fp.tile_x << "x" << fp.tile_y << ") working set "
                << ws_l1 << " B > L1D budget (" << effective_l1_limit << " B)";
            *reject_reason = oss.str();
            return false;
        }
    }

    return true;
}

uint64_t estimate_parallel_trips(const FuncNode &node,
                                 const FuncScheduleSpec &spec,
                                 uint64_t tx,
                                 uint64_t ty,
                                 bool is_gpu) {
    if (spec.stages.empty()) {
        return 1ULL;
    }
    const auto var_extents = compute_stage_var_extents(node, spec, 0);
    const LoopAnnotation target_ann = is_gpu ? LoopAnnotation::GPUBlock : LoopAnnotation::Parallel;
    const uint64_t w = dim_extent_u64(node, 0);
    const uint64_t h = dim_extent_u64(node, 1);

    uint64_t trips = 1ULL;
    bool found = false;
    for (const auto &b : spec.stages[0].bindings) {
        if (b.annotation != target_ann) {
            continue;
        }
        found = true;
        auto it = var_extents.find(b.var);
        uint64_t ext = 1ULL;
        if (it != var_extents.end()) {
            ext = it->second;
        } else if (b.var.find("tile") != std::string::npos ||
                   b.var.find("fused") != std::string::npos) {
            ext = saturating_mul(ceil_div(w, tx), ceil_div(h, ty));
        } else if (!b.var.empty() && b.var[0] == 'y') {
            ext = ceil_div(h, ty);
        } else if (!b.var.empty() && b.var[0] == 'x') {
            ext = ceil_div(w, tx);
        } else {
            ext = std::max<uint64_t>(1, ceil_div(h, ty));
        }
        trips = saturating_mul(trips, std::max<uint64_t>(1, ext));
    }
    return found ? std::max<uint64_t>(1, trips) : 1ULL;
}

// ============================================================================
// Equation 2: Cluster-Shared L2 Line/Tile-Buffer Cap & Peak Memory Limit
//   WorkingSet_L2(Tx, Ty) <= (0.75 * l2_capacity) / N_shared_threads (bytes),
//   where N_shared_threads = cores_per_l2_cluster * smt_threads_per_core when
//   l2_shared_across_cluster is true, else smt_threads_per_core.
//   Also enforces PeakMemory <= memory_limit_bytes when memory_limit_bytes > 0.
// ============================================================================
bool evaluate_rule2_l2_and_memory_limit(ScheduleTree &candidate,
                                        const DAGInfo &dag,
                                        const Subgraph &sg,
                                        const SubgraphFootprintPlan &plan,
                                        const HardwareProfile &hw,
                                        bool is_gpu,
                                        uint64_t memory_limit_bytes,
                                        std::string *reject_reason,
                                        const PrunerTuningConfig &ptune = PrunerTuningConfig{}) {
    const int smt = std::max(1, hw.core_topology.smt_threads_per_core);
    const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                  std::max(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                  1;
    const uint64_t n_shared_threads = static_cast<uint64_t>(cluster_cores * smt);
    (void)n_shared_threads;
    const uint64_t l2_capacity = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                     hw.cache_hierarchy.l2_bytes_per_core :
                                     1048576ULL;
    const double effective_sharers = static_cast<double>(cluster_cores) *
                                     (smt > 1 ? ptune.l2_smt_contention_factor : 1.0);
    const uint64_t l2_budget_per_thread = std::max<uint64_t>(
        1ULL, static_cast<uint64_t>((ptune.l2_utilization_cap * static_cast<double>(l2_capacity)) /
                                    std::max(1e-3, effective_sharers)));

    std::map<int, uint64_t> nested_l2_per_root;
    std::map<int, uint64_t> nested_heap_per_root;
    uint64_t total_root_alloc_bytes = 0;

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);

        if (spec->placement == PlacementKind::ComputeInline) {
            spec->est_l2_bytes = 0;
            continue;
        }

        if (spec->placement == PlacementKind::ComputeAt ||
            spec->placement == PlacementKind::StoreAtComputeAt) {
            spec->est_l2_bytes = fp.alloc_bytes;
            if (!is_gpu || spec->memory_type != MemoryType::GPUShared) {
                nested_l2_per_root[fp.root_host_idx] = saturating_add(
                    nested_l2_per_root[fp.root_host_idx], fp.alloc_bytes);
                if (spec->memory_type != MemoryType::Stack &&
                    spec->memory_type != MemoryType::Register &&
                    spec->memory_type != MemoryType::GPUShared) {
                    nested_heap_per_root[fp.root_host_idx] = saturating_add(
                        nested_heap_per_root[fp.root_host_idx], fp.alloc_bytes);
                }
            }
        } else {
            // PlacementKind::ComputeRoot
            if (!node.is_output) {
                total_root_alloc_bytes = saturating_add(total_root_alloc_bytes,
                                                        estimated_root_bytes_u64(node));
            }
            for (const auto &st : spec->stages) {
                if (st.rfactor.enabled) {
                    uint64_t rf_factor = static_cast<uint64_t>(std::max(1, st.rfactor.factor));
                    total_root_alloc_bytes = saturating_add(
                        total_root_alloc_bytes,
                        saturating_mul(estimated_root_bytes_u64(node), rf_factor));
                }
            }
        }
    }

    // Annotate root Funcs with their loop nest's per-thread L2 footprint and check L2 cap.
    uint64_t max_concurrent_thread_heap_bytes = 0;
    const uint64_t eff_threads = static_cast<uint64_t>(std::max(1, hw.core_topology.effective_threads()));

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement != PlacementKind::ComputeRoot) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);
        const uint64_t nested_l2 = nested_l2_per_root[f_idx];
        const uint64_t own_tile_bytes = saturating_mul(
            saturating_mul(saturating_mul(fp.tile_x, fp.tile_y), extra_dims_extent_u64(node)),
            bytes_per_point_u64(node));
        spec->est_l2_bytes = saturating_add(nested_l2, own_tile_bytes);

        if (!is_gpu && nested_l2 > l2_budget_per_thread) {
            std::ostringstream oss;
            oss << "Rule 2 (Cluster L2 cap): per-thread tile/line buffers in '" << node.name
                << "' require " << nested_l2 << " B > L2 budget/thread ("
                << l2_budget_per_thread << " B across " << n_shared_threads << " shared threads)";
            *reject_reason = oss.str();
            return false;
        }

        const uint64_t par_trips = estimate_parallel_trips(node, *spec, fp.tile_x, fp.tile_y, is_gpu);
        const uint64_t active_workers = is_gpu ? 1ULL : std::min<uint64_t>(par_trips, eff_threads);
        const uint64_t root_thread_heap = saturating_mul(active_workers, nested_heap_per_root[f_idx]);
        max_concurrent_thread_heap_bytes = std::max(max_concurrent_thread_heap_bytes, root_thread_heap);
    }

    // Also catch orphan nested producers whose root consumer lies outside `sg.func_indices`.
    if (!is_gpu) {
        for (const auto &[host_idx, nested_l2] : nested_l2_per_root) {
            if (nested_l2 > l2_budget_per_thread) {
                std::ostringstream oss;
                oss << "Rule 2 (Cluster L2 cap): nested tile/line buffers require "
                    << nested_l2 << " B > L2 budget/thread (" << l2_budget_per_thread << " B)";
                *reject_reason = oss.str();
                return false;
            }
        }
    }

    if (memory_limit_bytes > 0) {
        const uint64_t peak_bytes = saturating_add(total_root_alloc_bytes, max_concurrent_thread_heap_bytes);
        if (peak_bytes > memory_limit_bytes) {
            std::ostringstream oss;
            oss << "Rule 2 (Memory limit): peak subgraph allocation " << peak_bytes
                << " B exceeds memory_limit_bytes (" << memory_limit_bytes << " B)";
            *reject_reason = oss.str();
            return false;
        }
    }

    return true;
}

struct PlanePageSpec {
    uint64_t row_stride_bytes = 0;
    uint64_t active_rows = 1;
    uint64_t tile_span_bytes = 0;
    uint64_t active_planes = 1;
};

// Exact per-plane TLB page count from DESIGN.md Section 4.1 Equation 3:
//   Pages_plane = min(ceil((RowStrideBytes * ActiveRows) / page_size),
//                     ActiveRows * (ceil(TileSpanBytes / page_size) + 1))
uint64_t compute_plane_pages(const PlanePageSpec &ps, uint64_t page_size_bytes) {
    const uint64_t page_sz = std::max<uint64_t>(1, page_size_bytes);
    const uint64_t rows = std::max<uint64_t>(1, ps.active_rows);
    const uint64_t span_bytes = std::max<uint64_t>(1, ps.tile_span_bytes);
    const uint64_t stride_bytes = std::max<uint64_t>(span_bytes, ps.row_stride_bytes);

    const uint64_t contiguous_bound = ceil_div(saturating_mul(stride_bytes, rows), page_sz);
    const uint64_t strided_bound = saturating_mul(rows, saturating_add(ceil_div(span_bytes, page_sz), 1ULL));
    const uint64_t pages_per_plane = std::min(contiguous_bound, strided_bound);
    return saturating_mul(std::max<uint64_t>(1, ps.active_planes), pages_per_plane);
}

// Checks whether a planar dimension `dim_var` (d >= 2) is placed outside all spatial
// tile loops (`x`/`y`) in `host_spec.stages[0].reorder_vars`, so only 1 plane is active per tile.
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

PlanePageSpec build_buffer_plane_spec(const FuncNode &buf_node,
                                      const FuncScheduleSpec *buf_spec,
                                      uint64_t active_tx,
                                      uint64_t active_ty,
                                      uint64_t packed_stride_elems,
                                      const FuncNode &host_node,
                                      const FuncScheduleSpec &host_spec,
                                      bool host_has_reduction) {
    PlanePageSpec ps;
    const uint64_t w = packed_stride_elems > 0 ? packed_stride_elems : dim_extent_u64(buf_node, 0);
    const uint64_t h = dim_extent_u64(buf_node, 1);
    const uint64_t num_tuple = static_cast<uint64_t>(std::max(1, buf_node.num_tuple_elements));
    const uint64_t bpp_per_tuple = std::max<uint64_t>(1, bytes_per_point_u64(buf_node) / num_tuple);

    bool interleaved = false;
    uint64_t interleaved_channels = 1ULL;
    uint64_t planar_channels = 1ULL;

    if (buf_node.root_bounds.size() >= 3) {
        const std::string c_var = buf_node.root_bounds[2].var;
        const uint64_t c_ext = dim_extent_u64(buf_node, 2);
        if (buf_spec && !buf_spec->storage_order.empty() && buf_spec->storage_order[0] == c_var) {
            interleaved = true;
            interleaved_channels = c_ext;
        } else {
            // Check whether host loop nest hoisted channel loop outside spatial tile loops.
            std::string host_c_var = host_node.root_bounds.size() >= 3 ? host_node.root_bounds[2].var : "";
            if (!host_has_reduction && !host_c_var.empty() &&
                dim_extent_u64(host_node, 2) == c_ext &&
                is_channel_hoisted_outside_spatial_tile(host_node, host_spec, host_c_var)) {
                planar_channels = 1ULL;
            } else {
                planar_channels = c_ext;
            }
        }
        for (size_t d = 3; d < buf_node.root_bounds.size(); ++d) {
            planar_channels = saturating_mul(planar_channels, dim_extent_u64(buf_node, d));
        }
    }

    const uint64_t pixel_stride_bytes = interleaved ?
                                            saturating_mul(bpp_per_tuple, interleaved_channels) :
                                            bpp_per_tuple;
    ps.row_stride_bytes = saturating_mul(w, pixel_stride_bytes);
    ps.tile_span_bytes = saturating_mul(std::min<uint64_t>(w, std::max<uint64_t>(1, active_tx)),
                                        pixel_stride_bytes);
    ps.active_rows = std::min<uint64_t>(h, std::max<uint64_t>(1, active_ty));
    ps.active_planes = saturating_mul(num_tuple, planar_channels);
    return ps;
}

uint64_t compute_root_active_tlb_pages(int root_idx,
                                       uint64_t eval_tx,
                                       uint64_t eval_ty,
                                       const ScheduleTree &candidate,
                                       const DAGInfo &dag,
                                       const Subgraph &sg,
                                       const SubgraphFootprintPlan &plan,
                                       uint64_t page_size_bytes) {
    const FuncNode &rnode = dag.nodes[root_idx];
    const FuncScheduleSpec *rspec = find_spec(candidate, rnode);
    if (!rspec) {
        return 1ULL;
    }

    bool host_has_reduction = false;
    for (const auto &st : rnode.stages) {
        if (!st.rvars.empty()) {
            host_has_reduction = true;
            break;
        }
    }

    // Output buffer planes for `rnode`.
    PlanePageSpec out_ps = build_buffer_plane_spec(
        rnode, rspec, eval_tx, eval_ty, /*packed_stride_elems=*/0,
        rnode, *rspec, /*host_has_reduction=*/false);
    uint64_t active_pages = compute_plane_pages(out_ps, page_size_bytes);

    std::map<int, std::pair<uint64_t, uint64_t>> leaf_boxes;
    uint64_t dummy_ext_bytes = 0;
    std::unordered_set<int> visited;
    collect_active_read_leaves(root_idx, eval_tx, eval_ty, candidate, dag,
                               &leaf_boxes, &dummy_ext_bytes, &visited);

    std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());

    for (const auto &[p_idx, box] : leaf_boxes) {
        const FuncNode &pnode = dag.nodes[p_idx];
        const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
        const bool is_local_buf = sg_set.count(p_idx) && pspec &&
                                  (pspec->placement == PlacementKind::ComputeAt ||
                                   pspec->placement == PlacementKind::StoreAtComputeAt);
        if (is_local_buf && plan.by_func.count(p_idx)) {
            // Packed local tile/strip buffer occupies contiguous pages.
            const PerFuncFootprint &pfp = plan.by_func.at(p_idx);
            active_pages = saturating_add(active_pages, ceil_div(pfp.alloc_bytes, page_size_bytes));
        } else {
            PlanePageSpec in_ps = build_buffer_plane_spec(
                pnode, pspec, box.first, box.second, /*packed_stride_elems=*/0,
                rnode, *rspec, host_has_reduction);
            active_pages = saturating_add(active_pages, compute_plane_pages(in_ps, page_size_bytes));
        }
    }

    // If `rnode` has no Func producers, include external InputBuffer arguments from `dag.inferred_args`.
    if (leaf_boxes.empty()) {
        bool added_inferred = false;
        for (const auto &arg : dag.inferred_args) {
            if (!arg.is_input() || !arg.is_buffer()) {
                continue;
            }
            added_inferred = true;
            uint64_t arg_w = dim_extent_u64(rnode, 0);
            uint64_t arg_h = dim_extent_u64(rnode, 1);
            uint64_t arg_planes = 1ULL;
            if (!arg.argument_estimates.buffer_estimates.empty()) {
                const auto &be = arg.argument_estimates.buffer_estimates;
                if (!be.empty()) {
                    if (auto ce = as_const_int(be[0].extent)) {
                        arg_w = static_cast<uint64_t>(std::max<int64_t>(1, *ce));
                    }
                }
                if (be.size() >= 2) {
                    if (auto ce = as_const_int(be[1].extent)) {
                        arg_h = static_cast<uint64_t>(std::max<int64_t>(1, *ce));
                    }
                }
                for (size_t d = 2; d < be.size(); ++d) {
                    if (auto ce = as_const_int(be[d].extent)) {
                        arg_planes = saturating_mul(arg_planes,
                                                    static_cast<uint64_t>(std::max<int64_t>(1, *ce)));
                    }
                }
            } else if (arg.dimensions >= 3) {
                arg_planes = extra_dims_extent_u64(rnode);
            }

            if (!host_has_reduction && rnode.root_bounds.size() >= 3 &&
                is_channel_hoisted_outside_spatial_tile(rnode, *rspec, rnode.root_bounds[2].var) &&
                arg_planes == dim_extent_u64(rnode, 2)) {
                arg_planes = 1ULL;
            }

            const uint64_t elem_b = static_cast<uint64_t>(std::max(1, arg.type.bytes()));
            PlanePageSpec arg_ps;
            arg_ps.row_stride_bytes = saturating_mul(arg_w, elem_b);
            arg_ps.tile_span_bytes = saturating_mul(std::min(arg_w, eval_tx), elem_b);
            arg_ps.active_rows = std::min(arg_h, eval_ty);
            arg_ps.active_planes = arg_planes;
            active_pages = saturating_add(active_pages, compute_plane_pages(arg_ps, page_size_bytes));
        }

        if (!added_inferred && dummy_ext_bytes > 0) {
            PlanePageSpec fallback_in = out_ps;
            active_pages = saturating_add(active_pages, compute_plane_pages(fallback_in, page_size_bytes));
        }
    }

    return active_pages;
}

int min_child_split_factor(const StageScheduleSpec &st, const std::string &var_name) {
    int min_f = 1;
    for (const auto &sp : st.splits) {
        if (sp.old_var == var_name) {
            min_f = std::max(min_f, sp.factor);
        }
    }
    return min_f;
}

bool update_split_factor_for_dim(FuncScheduleSpec &spec,
                                 const FuncNode &node,
                                 size_t dim_index,
                                 int old_factor,
                                 int new_factor) {
    if (dim_index >= node.root_bounds.size() || new_factor < 1) {
        return false;
    }
    if (spec.stages.empty()) {
        return true;
    }
    const std::string dim_var = node.root_bounds[dim_index].var;
    bool updated_any = false;
    bool had_matching_split = false;
    for (auto &st : spec.stages) {
        std::unordered_set<std::string> vec_vars;
        for (const auto &b : st.bindings) {
            if (b.annotation == LoopAnnotation::Vectorize) {
                vec_vars.insert(b.var);
            }
        }
        for (auto &sp : st.splits) {
            if (!sp.is_rvar && sp.old_var == dim_var && !vec_vars.count(sp.inner_var)) {
                had_matching_split = true;
                const int min_legal = std::max(2, min_child_split_factor(st, sp.inner_var));
                const int clamped_factor = std::max(min_legal, new_factor);
                if ((sp.factor == old_factor || sp.factor > clamped_factor) &&
                    clamped_factor < sp.factor) {
                    sp.factor = clamped_factor;
                    updated_any = true;
                    break;
                }
            }
        }
    }
    return !had_matching_split || updated_any;
}

bool try_hoist_planar_channel_loop(FuncScheduleSpec &spec, const FuncNode &node) {
    if (node.root_bounds.size() < 3 || spec.stages.empty()) {
        return false;
    }
    const std::string c_var = node.root_bounds[2].var;
    if (dim_extent_u64(node, 2) <= 1 ||
        is_channel_hoisted_outside_spatial_tile(node, spec, c_var)) {
        return false;
    }

    bool changed = false;
    for (auto &st : spec.stages) {
        // Skip if `c_var` was already split or fused into another loop variable.
        bool split_or_fused = false;
        for (const auto &sp : st.splits) {
            if (sp.old_var == c_var || sp.outer_var == c_var || sp.inner_var == c_var) {
                split_or_fused = true;
                break;
            }
        }
        for (const auto &fu : st.fuses) {
            if (fu.var1 == c_var || fu.var2 == c_var || fu.fused_var == c_var) {
                split_or_fused = true;
                break;
            }
        }
        if (split_or_fused) {
            continue;
        }
        auto it = std::find(st.reorder_vars.begin(), st.reorder_vars.end(), c_var);
        if (it != st.reorder_vars.end() && std::next(it) != st.reorder_vars.end()) {
            st.reorder_vars.erase(it);
            st.reorder_vars.push_back(c_var);
            changed = true;
        } else if (st.reorder_vars.empty() && node.root_bounds.size() >= 3) {
            for (const auto &b : node.root_bounds) {
                if (b.var != c_var) {
                    st.reorder_vars.push_back(b.var);
                }
            }
            st.reorder_vars.push_back(c_var);
            changed = true;
        }
    }
    return changed;
}

bool try_inject_x_strip_split_for_tlb(FuncScheduleSpec &spec,
                                      const FuncNode &node,
                                      const ScheduleTree &candidate,
                                      int target_tx_elems) {
    if (node.root_bounds.empty() || target_tx_elems < 1 || !spec.compute_with_func.empty()) {
        return false;
    }
    for (const auto &other : candidate.funcs) {
        if (other.compute_with_func == node.name) {
            return false;
        }
    }
    const std::string x_var = node.root_bounds[0].var;

    // First prefer narrowing an existing non-vectorized X tile split or `tile_x`.
    if (spec.tile_x > target_tx_elems) {
        int old_tx = spec.tile_x;
        if (update_split_factor_for_dim(spec, node, /*dim_index=*/0, old_tx, target_tx_elems)) {
            spec.tile_x = std::max(target_tx_elems, 2);
            if (!spec.stages.empty()) {
                for (const auto &sp : spec.stages[0].splits) {
                    if (!sp.is_rvar && sp.old_var == x_var) {
                        spec.tile_x = sp.factor;
                        break;
                    }
                }
            }
            return true;
        }
    }

    if (spec.stages.empty()) {
        return false;
    }

    // If stage 0 only split `x -> (xo, xi)` for vectorization, split `xo` into X-strips
    // provided no child producer or fuse directive references `xo` directly.
    StageScheduleSpec &s0 = spec.stages[0];
    std::string vec_outer_var;
    int vec_factor = 1;
    for (const auto &sp : s0.splits) {
        if (!sp.is_rvar && sp.old_var == x_var) {
            vec_outer_var = sp.outer_var;
            vec_factor = std::max(1, sp.factor);
            break;
        }
    }
    if (vec_outer_var.empty()) {
        return false;
    }

    const int outer_strip_factor = std::max(1, target_tx_elems / vec_factor);
    if (outer_strip_factor <= 1 ||
        static_cast<uint64_t>(target_tx_elems) >= dim_extent_u64(node, 0)) {
        return false;
    }

    for (const auto &fu : s0.fuses) {
        if (fu.var1 == vec_outer_var || fu.var2 == vec_outer_var) {
            return false;
        }
    }
    for (const auto &other : candidate.funcs) {
        if ((other.compute_at_func == node.name && other.compute_at_var == vec_outer_var) ||
            (other.store_at_func == node.name && other.store_at_var == vec_outer_var)) {
            return false;
        }
    }

    const std::string strip_o = vec_outer_var + "_tlb_o";
    const std::string strip_i = vec_outer_var + "_tlb_i";
    for (const auto &sp : s0.splits) {
        if (sp.outer_var == strip_o || sp.inner_var == strip_i) {
            return false;
        }
    }

    SplitDirective strip_split;
    strip_split.old_var = vec_outer_var;
    strip_split.outer_var = strip_o;
    strip_split.inner_var = strip_i;
    strip_split.factor = outer_strip_factor;
    strip_split.tail = s0.stage_index == 0 ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf;
    strip_split.is_rvar = false;
    s0.splits.push_back(strip_split);

    auto rv_it = std::find(s0.reorder_vars.begin(), s0.reorder_vars.end(), vec_outer_var);
    if (rv_it != s0.reorder_vars.end()) {
        size_t idx = static_cast<size_t>(std::distance(s0.reorder_vars.begin(), rv_it));
        s0.reorder_vars[idx] = strip_i;
        s0.reorder_vars.insert(s0.reorder_vars.begin() + static_cast<std::ptrdiff_t>(idx + 1), strip_o);
    }
    for (auto &b : s0.bindings) {
        if (b.var == vec_outer_var && b.annotation == LoopAnnotation::Parallel) {
            b.var = strip_o;
        }
    }
    spec.tile_x = vec_factor * outer_strip_factor;
    return true;
}

// ============================================================================
// Equation 3: Span-Aware TLB Page Thrashing Guard (with In-Place Strip/Channel Repair)
//   Pages_plane(Tx, Ty) = min(ceil((RowStrideBytes * ActiveRows) / page_size_bytes),
//                             ActiveRows * (ceil(TileSpanBytes(Tx) / page_size_bytes) + 1))
//   ActivePages(Tx, Ty, C) = sum_{b, c} Pages_{plane, b, c}(Tx, Ty) <= 0.80 * tlb_entries
// ============================================================================
bool evaluate_and_repair_rule3_tlb_pages(ScheduleTree &candidate,
                                         const DAGInfo &dag,
                                         const Subgraph &sg,
                                         SubgraphFootprintPlan &plan,
                                         const TraceReport &trace,
                                         const HardwareProfile &hw,
                                         bool is_gpu,
                                         bool *repaired_tlb,
                                         std::string *reject_reason,
                                         const PrunerTuningConfig &ptune = PrunerTuningConfig{}) {
    const uint64_t page_size = static_cast<uint64_t>(
        hw.cache_hierarchy.page_size_bytes > 0 ? hw.cache_hierarchy.page_size_bytes : 4096);
    const uint64_t tlb_entries = static_cast<uint64_t>(
        hw.cache_hierarchy.tlb_entries > 0 ? hw.cache_hierarchy.tlb_entries : 1024);
    const uint64_t tlb_budget = std::max<uint64_t>(
        1ULL, static_cast<uint64_t>(std::floor(ptune.tlb_utilization_cap * static_cast<double>(tlb_entries))));

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);

        if (spec->placement == PlacementKind::ComputeInline) {
            spec->est_tlb_pages = 0;
            continue;
        }
        if (spec->placement != PlacementKind::ComputeRoot) {
            spec->est_tlb_pages = std::max<uint64_t>(1ULL, ceil_div(fp.alloc_bytes, page_size));
            continue;
        }

        uint64_t pages = compute_root_active_tlb_pages(
            f_idx, fp.tile_x, fp.tile_y, candidate, dag, sg, plan, page_size);
        spec->est_tlb_pages = pages;

        if (is_gpu || pages <= tlb_budget) {
            continue;
        }

        // Attempt safe in-place TLB repair on CPU:
        //   1. Halve `tile_y` iteratively down toward 1.
        //   2. Hoist planar channel loop outermost in `reorder_vars`.
        //   3. Narrow `tile_x` / inject an X-strip split so TileSpanBytes <= page_size.
        bool mutated = false;
        while (pages > tlb_budget && spec->tile_y > 1) {
            int old_ty = spec->tile_y;
            int next_ty = std::max(1, old_ty / 2);
            if (!update_split_factor_for_dim(*spec, node, /*dim_index=*/1, old_ty, next_ty)) {
                break;
            }
            if (!spec->stages.empty() && node.root_bounds.size() >= 2) {
                const std::string y_var = node.root_bounds[1].var;
                bool synced = false;
                for (const auto &sp : spec->stages[0].splits) {
                    if (!sp.is_rvar && sp.old_var == y_var) {
                        spec->tile_y = sp.factor;
                        synced = true;
                        break;
                    }
                }
                if (!synced) {
                    spec->tile_y = next_ty;
                }
            } else {
                spec->tile_y = next_ty;
            }
            if (spec->tile_y == old_ty) {
                break;
            }
            mutated = true;
            plan = compute_subgraph_footprints(candidate, dag, trace, sg, hw);
            const auto &updated_fp = plan.by_func.at(f_idx);
            pages = compute_root_active_tlb_pages(
                f_idx, updated_fp.tile_x, updated_fp.tile_y, candidate, dag, sg, plan, page_size);
        }

        if (pages > tlb_budget && try_hoist_planar_channel_loop(*spec, node)) {
            mutated = true;
            const auto &updated_fp = plan.by_func.at(f_idx);
            pages = compute_root_active_tlb_pages(
                f_idx, updated_fp.tile_x, updated_fp.tile_y, candidate, dag, sg, plan, page_size);
        }

        if (pages > tlb_budget) {
            const int nat_lanes = std::max(1, hw.simd.natural_lanes(primary_type(node)));
            const uint64_t elem_b = std::max<uint64_t>(
                1, bytes_per_point_u64(node) / static_cast<uint64_t>(std::max(1, node.num_tuple_elements)));
            const int page_elems = std::max(nat_lanes, static_cast<int>(page_size / elem_b));
            if (try_inject_x_strip_split_for_tlb(*spec, node, candidate, page_elems)) {
                mutated = true;
                plan = compute_subgraph_footprints(candidate, dag, trace, sg, hw);
                const auto &updated_fp = plan.by_func.at(f_idx);
                pages = compute_root_active_tlb_pages(
                    f_idx, updated_fp.tile_x, updated_fp.tile_y, candidate, dag, sg, plan, page_size);
            }
        }

        spec->est_tlb_pages = pages;
        if (pages <= tlb_budget) {
            if (mutated) {
                *repaired_tlb = true;
            }
        } else {
            std::ostringstream oss;
            oss << "Rule 3 (TLB thrashing guard): Func '" << node.name
                << "' touches " << pages << " active pages > 0.80 * tlb_entries ("
                << tlb_budget << " pages)";
            *reject_reason = oss.str();
            return false;
        }
    }

    return true;
}

int64_t sum_inlined_loads(const FuncNode &node,
                          const ScheduleTree &candidate,
                          const DAGInfo &dag,
                          int depth = 0) {
    if (depth > 8) {
        return 0;
    }
    int64_t extra_loads = 0;
    for (const std::string &pname : node.producers) {
        const FuncNode *pnode = dag.find_node(pname);
        if (!pnode) {
            continue;
        }
        const FuncScheduleSpec *pspec = find_spec(candidate, *pnode);
        if (pspec && pspec->placement == PlacementKind::ComputeInline) {
            for (const auto &pst : pnode->stages) {
                extra_loads += pst.ops.loads;
            }
            extra_loads += sum_inlined_loads(*pnode, candidate, dag, depth + 1);
        }
    }
    return extra_loads;
}

// ============================================================================
// Equation 4: Vector / Thread Register Pressure Unroll Cap
//   LiveVectorsPerIter = max(2, tuple_elems + min(loads, 6))
//   MaxUnroll = max(1, floor(0.75 * num_vector_registers / LiveVectorsPerIter))
// ============================================================================
bool evaluate_rule4_register_unroll_cap(const ScheduleTree &candidate,
                                        const DAGInfo &dag,
                                        const Subgraph &sg,
                                        const HardwareProfile &hw,
                                        bool is_gpu,
                                        std::string *reject_reason,
                                        const PrunerTuningConfig &ptune = PrunerTuningConfig{}) {
    const int cpu_vec_regs = std::max(1, hw.simd.num_vector_registers);
    const int gpu_thread_regs = hw.gpu.max_registers_per_thread > 0 ?
                                    std::min(64, hw.gpu.max_registers_per_thread) :
                                    32;
    const int available_regs = is_gpu ? std::max(cpu_vec_regs, gpu_thread_regs) : cpu_vec_regs;

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        const FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement == PlacementKind::ComputeInline) {
            continue;
        }

        const int tuple_elems = std::max(1, node.num_tuple_elements);
        const int64_t inlined_loads = sum_inlined_loads(node, candidate, dag);
        const size_t num_stages = std::max<size_t>(1, node.stages.size());

        for (size_t s = 0; s < num_stages; ++s) {
            int64_t stage_loads = (s < node.stages.size()) ? node.stages[s].ops.loads : 1;
            if (s == 0) {
                stage_loads += inlined_loads;
            }
            const int capped_loads = static_cast<int>(std::min<int64_t>(std::max<int64_t>(0, stage_loads), 6));
            const int live_vectors_per_iter = std::max(2, tuple_elems + capped_loads);
            const int max_unroll = std::max(
                1, static_cast<int>(std::floor(ptune.register_unroll_utilization_cap *
                                               static_cast<double>(available_regs) /
                                               static_cast<double>(live_vectors_per_iter))));

            int spatial_unroll = (s == 0) ? std::max(1, spec->unroll_factor) : 1;
            int channel_unroll = 1;
            int rvar_unroll = 1;

            if (s < spec->stages.size()) {
                const auto var_extents = compute_stage_var_extents(node, *spec, s);
                int binding_spatial_prod = 1;
                for (const auto &b : spec->stages[s].bindings) {
                    if (b.annotation != LoopAnnotation::Unroll) {
                        continue;
                    }
                    int ext = 1;
                    auto it = var_extents.find(b.var);
                    if (it != var_extents.end()) {
                        ext = static_cast<int>(std::min<uint64_t>(it->second, 1024ULL));
                    }
                    if (b.is_rvar) {
                        rvar_unroll = std::min(1024, rvar_unroll * std::max(1, ext));
                    } else if (b.var.rfind("pg_ci", 0) == 0 && ext <= 4) {
                        // Small channel unrolling (`c in 0..3`) shares spatial/coordinate loads
                        // across channels via CSE, adding only `(c_ext - 1)` output registers.
                        channel_unroll = std::max(channel_unroll, ext);
                    } else {
                        binding_spatial_prod = std::min(1024, binding_spatial_prod * std::max(1, ext));
                    }
                }
                spatial_unroll = std::max(spatial_unroll, binding_spatial_prod);
            }

            const int total_live_regs = spatial_unroll * live_vectors_per_iter +
                                        (channel_unroll - 1) * tuple_elems;
            const int reg_budget = std::max(
                2, static_cast<int>(std::floor(ptune.register_total_utilization_cap *
                                               static_cast<double>(available_regs))));
            if (spatial_unroll > max_unroll || total_live_regs > reg_budget) {
                std::ostringstream oss;
                oss << "Rule 4 (Register pressure unroll cap): Func '" << node.name
                    << "' stage " << s << " spatial unroll " << spatial_unroll
                    << " (channel_unroll=" << channel_unroll << ", live_regs=" << total_live_regs
                    << ") > RegBudget (" << reg_budget << ", Regs=" << available_regs << ")";
                *reject_reason = oss.str();
                return false;
            }

            // Small constant RDom unrolling accumulates into the same destination
            // registers, whereas huge RDom unrolling blows up instruction cache & temporaries.
            const int max_rvar_unroll = std::max(ptune.max_rvar_unroll, max_unroll * 4);
            if (rvar_unroll > max_rvar_unroll) {
                std::ostringstream oss;
                oss << "Rule 4 (RDom unroll cap): Func '" << node.name
                    << "' stage " << s << " RVar unroll " << rvar_unroll
                    << " > cap (" << max_rvar_unroll << ")";
                *reject_reason = oss.str();
                return false;
            }
        }
    }

    return true;
}

uint64_t total_func_base_alu_ops(const FuncNode &node) {
    if (node.stages.empty()) {
        return estimated_root_points_u64(node);
    }
    uint64_t total = 0;
    for (const auto &st : node.stages) {
        uint64_t pure_pts = 1ULL;
        if (!st.pure_dims.empty()) {
            for (const auto &d : st.pure_dims) {
                pure_pts = saturating_mul(pure_pts,
                                          static_cast<uint64_t>(std::max<int64_t>(1, d.extent_est)));
            }
        } else {
            pure_pts = estimated_root_points_u64(node);
        }
        uint64_t rdom_pts = 1ULL;
        for (const auto &r : st.rvars) {
            rdom_pts = saturating_mul(rdom_pts,
                                      static_cast<uint64_t>(std::max<int64_t>(1, r.extent_est)));
        }
        const uint64_t stage_pts = saturating_mul(pure_pts, rdom_pts);
        const uint64_t alu_per_pt = static_cast<uint64_t>(std::max<int64_t>(1, st.ops.total_alu_ops()));
        total = saturating_add(total, saturating_mul(stage_pts, alu_per_pt));
    }
    return std::max<uint64_t>(1, total);
}

bool stage_is_vectorized_or_threaded(const FuncScheduleSpec &spec, size_t stage_idx, bool is_gpu) {
    if (stage_idx >= spec.stages.size()) {
        return false;
    }
    for (const auto &b : spec.stages[stage_idx].bindings) {
        if (is_gpu) {
            if (b.annotation == LoopAnnotation::GPUThread ||
                b.annotation == LoopAnnotation::GPULane ||
                b.annotation == LoopAnnotation::Vectorize) {
                return true;
            }
        } else {
            if (b.annotation == LoopAnnotation::Vectorize) {
                return true;
            }
        }
    }
    return false;
}

// ============================================================================
// Equation 5: Recompute- & Fanout-Aware Roofline Lower-Bound Model & Root Filter
//   Physical units:
//     - PeakFLOPs (`peak_fp32_gflops`): GFLOP/s = 10^9 FLOP/s = 1 FLOP / ns
//     - BW_DRAM (`sustained_dram_bw_gbps`): GB/s = 10^9 B/s = 1 Byte / ns
//     - T_LB (ns) = max(EffectiveFLOPs / PeakFLOPs, Bytes_DRAM / BW_DRAM)
//                   + T_parallel_imbalance_ns
//   Prunes local `ComputeRoot` on non-cut subgraph-internal producers when:
//     I_producer < 0.25 * I_ridge AND T_LB(fused) <= 1.05 * T_LB(root)
//     without L1D / L2 / GPUShared capacity overflow.
// ============================================================================
bool evaluate_rule5_roofline_and_fusion_filter(ScheduleTree &candidate,
                                               const DAGInfo &dag,
                                               const TraceReport &trace,
                                               const Subgraph &sg,
                                               const SubgraphFootprintPlan &plan,
                                               const HardwareProfile &hw,
                                               bool is_gpu,
                                               double *roofline_ns_out,
                                               std::string *reject_reason,
                                               const PrunerTuningConfig &ptune = PrunerTuningConfig{}) {
    const double peak_flops_per_ns = std::max(1e-3, hw.memory_system.peak_fp32_gflops);
    const double dram_bytes_per_ns = std::max(1e-3, hw.memory_system.sustained_dram_bw_gbps);
    const double ridge_flops_per_byte = hw.memory_system.ridge_point_flops_per_byte > 0.0 ?
                                            hw.memory_system.ridge_point_flops_per_byte :
                                            (peak_flops_per_ns / dram_bytes_per_ns);

    const std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    const std::unordered_set<int> cut_sinks(sg.root_cut_func_indices.begin(),
                                            sg.root_cut_func_indices.end());

    const uint64_t target_parallel_units = is_gpu ?
                                               static_cast<uint64_t>(std::max(1, hw.gpu.compute_units)) :
                                               static_cast<uint64_t>(std::max(1, hw.core_topology.effective_threads()));

    double total_effective_flops = 0.0;
    double total_dram_bytes = 0.0;
    double total_imbalance_and_launch_ns = 0.0;

    // Accumulate ComputeInline producer FLOPs into their enclosing realized host Func
    // so per-Func `est_roofline_ns` sums over realized Funcs equal total Roofline latency.
    std::map<int, double> inlined_flops_into_host;
    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement != PlacementKind::ComputeInline) {
            continue;
        }
        spec->est_roofline_ns = 0.0;
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);
        const FuncScheduleSpec *exec_spec = spec;
        if (fp.root_host_idx >= 0 && static_cast<size_t>(fp.root_host_idx) < dag.nodes.size()) {
            if (const FuncScheduleSpec *hs = find_spec(candidate, dag.nodes[fp.root_host_idx])) {
                exec_spec = hs;
            }
        }
        const double base_ops = static_cast<double>(total_func_base_alu_ops(node));
        const bool is_vec = stage_is_vectorized_or_threaded(*exec_spec, 0, is_gpu);
        double vec_penalty = 1.0;
        if (!is_vec) {
            vec_penalty = is_gpu ?
                              static_cast<double>(std::max(1, hw.gpu.warp_or_simdgroup_width)) :
                              static_cast<double>(std::max(1, hw.simd.natural_lanes(primary_type(node))));
        }
        const double inline_flops = base_ops * fp.recompute_rho * vec_penalty;
        inlined_flops_into_host[fp.root_host_idx] += inline_flops;
        total_effective_flops += inline_flops;
    }

    // Track per-Func compute and DRAM costs for realized (non-inline) Funcs.
    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement == PlacementKind::ComputeInline) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);

        // 1. Effective FLOPs / ALU ops with recompute multiplier & vectorization penalty.
        const double base_ops = static_cast<double>(total_func_base_alu_ops(node));
        double vec_penalty = 1.0;
        const bool is_vec = stage_is_vectorized_or_threaded(*spec, 0, is_gpu);
        if (!is_vec) {
            if (is_gpu) {
                vec_penalty = static_cast<double>(std::max(1, hw.gpu.warp_or_simdgroup_width));
            } else {
                vec_penalty = static_cast<double>(std::max(1, hw.simd.natural_lanes(primary_type(node))));
            }
        }

        // Gather/scatter scalarization penalty from static analysis or proxy trace.
        for (const auto &st : node.stages) {
            if (st.has_scatter_store) {
                vec_penalty *= st.motif == StageMotif::HistogramScatter ? 2.0 : 1.5;
                break;
            }
        }
        if (trace.trace_succeeded) {
            auto tit = trace.func_summaries.find(node.name);
            if (tit != trace.func_summaries.end() && tit->second.inner_load_stride_abs > 1) {
                vec_penalty *= 1.25;
            }
        }

        // Native narrow-precision SIMD throughput bonus (FP16 / int8 dot product).
        const Type out_t = primary_type(node);
        if (!is_gpu && is_vec) {
            if (out_t.is_float() && out_t.bits() == 16 && hw.simd.fp16_native) {
                vec_penalty *= 0.5;
            } else if (out_t.bits() == 8 && hw.simd.dot_product_i8 &&
                       !node.stages.empty() && node.stages[0].ops.narrow_ops > 0) {
                vec_penalty *= 0.5;
            }
        }

        const double own_flops = base_ops * fp.recompute_rho * vec_penalty;
        const double func_flops = own_flops + inlined_flops_into_host[f_idx];

        // 2. DRAM traffic bytes for this Func.
        double func_dram_bytes = 0.0;
        if (spec->placement == PlacementKind::ComputeRoot) {
            // Writing this ComputeRoot realization to memory.
            func_dram_bytes += static_cast<double>(estimated_root_bytes_u64(node));

            // Reading upstream ComputeRoot or external buffers into this root loop nest.
            std::map<int, std::pair<uint64_t, uint64_t>> leaf_boxes;
            uint64_t ext_tile_bytes = 0;
            std::unordered_set<int> visited;
            collect_active_read_leaves(f_idx, fp.tile_x, fp.tile_y, candidate, dag,
                                       &leaf_boxes, &ext_tile_bytes, &visited);

            for (const auto &[p_idx, box] : leaf_boxes) {
                (void)box;
                const FuncNode &pnode = dag.nodes[p_idx];
                const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
                const bool p_is_root = !sg_set.count(p_idx) || !pspec ||
                                       pspec->placement == PlacementKind::ComputeRoot;
                if (p_is_root) {
                    const EdgeSpanInfo edge = summarize_edge(pnode, node);
                    const uint64_t h_p = dim_extent_u64(pnode, 1);
                    const double strip_halo_factor =
                        (fp.tile_y < h_p && edge.span_y > 1) ?
                            static_cast<double>(fp.tile_y + edge.span_y - 1) /
                                static_cast<double>(fp.tile_y) :
                            1.0;
                    func_dram_bytes += static_cast<double>(estimated_root_bytes_u64(pnode)) *
                                       std::min(2.0, strip_halo_factor);
                }
            }

            if (leaf_boxes.empty() && ext_tile_bytes > 0) {
                uint64_t ext_root_bytes = 0;
                for (const auto &arg : dag.inferred_args) {
                    if (arg.is_input() && arg.is_buffer()) {
                        uint64_t pts = estimated_root_points_u64(node);
                        if (!arg.argument_estimates.buffer_estimates.empty()) {
                            pts = 1ULL;
                            for (const auto &r : arg.argument_estimates.buffer_estimates) {
                                if (auto ce = as_const_int(r.extent)) {
                                    pts = saturating_mul(
                                        pts, static_cast<uint64_t>(std::max<int64_t>(1, *ce)));
                                }
                            }
                        }
                        ext_root_bytes = saturating_add(
                            ext_root_bytes,
                            saturating_mul(pts, static_cast<uint64_t>(std::max(1, arg.type.bytes()))));
                    }
                }
                const uint64_t max_reasonable_in = saturating_mul(
                    std::max<uint64_t>(64ULL, estimated_root_bytes_u64(node)), 16ULL);
                ext_root_bytes = std::min<uint64_t>(ext_root_bytes, max_reasonable_in);
                if (ext_root_bytes == 0) {
                    ext_root_bytes = estimated_root_bytes_u64(node);
                }
                func_dram_bytes += static_cast<double>(ext_root_bytes);
            }
        }

        const double ideal_func_ns = std::max(func_flops / peak_flops_per_ns,
                                              func_dram_bytes / dram_bytes_per_ns);

        // 3. Parallel wave imbalance & OS thread-pool / GPU kernel launch overhead on ComputeRoot stages.
        double func_imbalance_ns = 0.0;
        if (spec->placement == PlacementKind::ComputeRoot) {
            const uint64_t trips = estimate_parallel_trips(node, *spec, fp.tile_x, fp.tile_y, is_gpu);
            const bool tiny_serial_table = (!is_gpu && trips <= 1 &&
                                            estimated_root_points_u64(node) < ptune.tiny_serial_table_max_points);
            double wave_imbalance_ns = 0.0;
            if (!tiny_serial_table) {
                const uint64_t waves = ceil_div(trips, target_parallel_units);
                const double utilization = static_cast<double>(trips) /
                                           static_cast<double>(std::max<uint64_t>(
                                               1, saturating_mul(waves, target_parallel_units)));
                wave_imbalance_ns = ideal_func_ns * ((1.0 / std::max(1e-4, utilization)) - 1.0);
            }
            const double launch_overhead_ns =
                is_gpu ? ptune.gpu_kernel_launch_ns :
                         (trips > 1 ? (ptune.cpu_parallel_barrier_ns +
                                       ptune.cpu_per_task_dispatch_ns *
                                           std::min<double>(static_cast<double>(trips), 512.0)) :
                                      0.0);
            func_imbalance_ns = wave_imbalance_ns + launch_overhead_ns;
        }

        spec->est_roofline_ns = ideal_func_ns + func_imbalance_ns;
        total_effective_flops += own_flops;
        total_dram_bytes += func_dram_bytes;
        total_imbalance_and_launch_ns += func_imbalance_ns;
    }

    *roofline_ns_out = std::max(total_effective_flops / peak_flops_per_ns,
                                total_dram_bytes / dram_bytes_per_ns) +
                       total_imbalance_and_launch_ns;

    // 4. Local `ComputeRoot` regime filter on non-cut subgraph-internal producers.
    const uint64_t l1d_budget = static_cast<uint64_t>(
        ptune.l1d_utilization_cap *
        static_cast<double>(hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                hw.cache_hierarchy.l1d_bytes_per_core :
                                32768ULL));
    const int smt = std::max(1, hw.core_topology.smt_threads_per_core);
    const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                  std::max(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                  1;
    const double eff_sharers = static_cast<double>(cluster_cores) *
                               (smt > 1 ? ptune.l2_smt_contention_factor : 1.0);
    const uint64_t l2_budget_per_thread = std::max<uint64_t>(
        1ULL, static_cast<uint64_t>(
                  (ptune.l2_utilization_cap * static_cast<double>(hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                                                      hw.cache_hierarchy.l2_bytes_per_core :
                                                                      1048576ULL)) /
                  std::max(1e-3, eff_sharers)));
    const uint64_t gpu_shared_limit = hw.gpu.threadgroup_memory_bytes > 0 ?
                                          hw.gpu.threadgroup_memory_bytes :
                                          49152ULL;

    for (int f_idx : sg.func_indices) {
        const FuncNode &pnode = dag.nodes[f_idx];
        const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
        if (!pspec || pspec->placement != PlacementKind::ComputeRoot) {
            continue;
        }
        if (pnode.is_structural_cut || pnode.is_output || pnode.is_extern ||
            cut_sinks.count(f_idx) || pnode.consumers.empty()) {
            continue;
        }

        // Skip stages with scatter stores or sequential self-recurrences where root staging may be required.
        bool skip_for_motif = false;
        for (const auto &st : pnode.stages) {
            if (st.has_scatter_store || st.has_sequential_self_dep ||
                st.motif == StageMotif::HistogramScatter ||
                st.motif == StageMotif::SequentialRecurrence ||
                st.motif == StageMotif::ExternStage) {
                skip_for_motif = true;
                break;
            }
        }
        if (skip_for_motif) {
            continue;
        }

        // Ensure all consumers of `pnode` reside inside this subgraph.
        std::vector<int> internal_consumers;
        bool has_external_consumer = false;
        for (const std::string &cname : pnode.consumers) {
            auto cit = dag.name_to_index.find(cname);
            if (cit == dag.name_to_index.end() || !sg_set.count(cit->second)) {
                has_external_consumer = true;
                break;
            }
            internal_consumers.push_back(cit->second);
        }
        if (has_external_consumer || internal_consumers.empty()) {
            continue;
        }

        const double p_flops = static_cast<double>(total_func_base_alu_ops(pnode));
        const double p_root_bytes = static_cast<double>(estimated_root_bytes_u64(pnode));

        // Root DRAM traffic attributable to `pnode` = write(P) + consumer_reads(P) + input_reads(P).
        double p_input_bytes = 0.0;
        for (const std::string &up_name : pnode.producers) {
            if (const FuncNode *up = dag.find_node(up_name)) {
                p_input_bytes += static_cast<double>(estimated_root_bytes_u64(*up));
            }
        }
        if (p_input_bytes == 0.0 && !pnode.stages.empty() && pnode.stages[0].ops.loads > 0) {
            p_input_bytes = p_root_bytes;
        }

        // Count distinct root consumer nests reading `pnode`.
        std::set<int> consumer_roots;
        double consumers_flops = 0.0;
        double consumers_out_bytes = 0.0;
        bool any_gather_edge = false;
        uint64_t fused_tile_bytes_sum = 0;
        uint64_t fused_ring_bytes_sum = 0;
        double fused_rho_sum = 0.0;

        for (int c_idx : internal_consumers) {
            const FuncNode &cnode = dag.nodes[c_idx];
            const PerFuncFootprint &cfp = plan.by_func.at(c_idx);
            consumer_roots.insert(cfp.root_host_idx);
            consumers_flops += static_cast<double>(total_func_base_alu_ops(cnode)) * cfp.recompute_rho;
            if (const FuncScheduleSpec *cspec = find_spec(candidate, cnode)) {
                if (cspec->placement == PlacementKind::ComputeRoot) {
                    consumers_out_bytes += static_cast<double>(estimated_root_bytes_u64(cnode));
                }
            }

            const EdgeSpanInfo edge = summarize_edge(pnode, cnode);
            if (edge.has_gather) {
                any_gather_edge = true;
            }

            const uint64_t nat_lanes = static_cast<uint64_t>(
                std::max(1, hw.simd.natural_lanes(primary_type(cnode))));
            const uint64_t ref_tx = std::max<uint64_t>(
                cfp.tile_x > 1 ? cfp.tile_x : nat_lanes * 4ULL, nat_lanes * 2ULL);
            const uint64_t ref_ty = cfp.tile_y > 1 ? cfp.tile_y : 8ULL;
            auto [need_x, need_y] = propagate_tile_across_edge(ref_tx, ref_ty, pnode, edge);

            const uint64_t bpp_extra = saturating_mul(extra_dims_extent_u64(pnode),
                                                      bytes_per_point_u64(pnode));
            const uint64_t tile_b = saturating_mul(saturating_mul(need_x, need_y), bpp_extra);
            const uint64_t ring_b = saturating_mul(saturating_mul(need_x, std::max<uint64_t>(1, edge.span_y)),
                                                   bpp_extra);
            fused_tile_bytes_sum = saturating_add(fused_tile_bytes_sum, tile_b);
            fused_ring_bytes_sum = saturating_add(fused_ring_bytes_sum, ring_b);

            const uint64_t w_p = dim_extent_u64(pnode, 0);
            const uint64_t h_p = dim_extent_u64(pnode, 1);
            const double ox = (ref_tx < w_p) ?
                                  static_cast<double>(need_x) / static_cast<double>(ref_tx) :
                                  1.0;
            const double oy = (!is_gpu && !edge.is_downsample && !edge.is_upsample) ?
                                  1.0 :  // Sliding-window `StoreAtComputeAt` eliminates Y recompute on CPU
                                  ((ref_ty < h_p) ?
                                       static_cast<double>(need_y) / static_cast<double>(ref_ty) :
                                       1.0);
            fused_rho_sum += cfp.recompute_rho * ox * oy;
        }

        if (any_gather_edge) {
            continue;
        }

        const double num_root_reads = static_cast<double>(std::max<size_t>(1, consumer_roots.size()));
        const double p_stage_dram_bytes = p_input_bytes + p_root_bytes * (1.0 + num_root_reads);
        const double arithmetic_intensity = p_flops / std::max(1.0, p_stage_dram_bytes);

        if (arithmetic_intensity >= ptune.roofline_memory_bound_ridge_ratio * ridge_flops_per_byte) {
            continue;
        }

        // Check whether a fused realization fits in L1D/GPUShared or L2 without overflow.
        const bool fits_cache = is_gpu ?
                                    (fused_tile_bytes_sum <= gpu_shared_limit) :
                                    (fused_tile_bytes_sum <= l1d_budget ||
                                     fused_ring_bytes_sum <= l2_budget_per_thread);
        if (!fits_cache) {
            continue;
        }

        // Compare local Roofline lower bounds for `root` vs `fused` across (P + consumers).
        const double fused_rho = (consumer_roots.size() <= 1 && internal_consumers.size() > 1) ?
                                     // Consumers share one common root tile when fused together!
                                     (fused_rho_sum / static_cast<double>(internal_consumers.size())) :
                                     std::max(1.0, fused_rho_sum);

        const double flops_root = p_flops + consumers_flops;
        const double bytes_root = p_input_bytes + p_root_bytes * (1.0 + num_root_reads) + consumers_out_bytes;
        const double t_lb_root = std::max(flops_root / peak_flops_per_ns,
                                          bytes_root / dram_bytes_per_ns);

        const double flops_fused = p_flops * fused_rho + consumers_flops;
        const double bytes_fused = p_input_bytes * std::max(1.0, num_root_reads) + consumers_out_bytes;
        const double t_lb_fused = std::max(flops_fused / peak_flops_per_ns,
                                           bytes_fused / dram_bytes_per_ns);

        if (t_lb_fused <= ptune.roofline_fusion_tolerance * t_lb_root && bytes_fused < bytes_root) {
            std::ostringstream oss;
            oss << "Rule 5 (Roofline fusion filter): internal producer '" << pnode.name
                << "' is memory-bound (I=" << arithmetic_intensity
                << " < " << ptune.roofline_memory_bound_ridge_ratio << "*I_ridge="
                << (ptune.roofline_memory_bound_ridge_ratio * ridge_flops_per_byte)
                << ") and fusion lowers/matches T_LB (" << t_lb_fused
                << " ns vs root " << t_lb_root << " ns) within cache budget";
            *reject_reason = oss.str();
            return false;
        }
    }

    return true;
}

// Classifies a candidate into a coarse placement-strategy archetype and a fine
// placement signature so `filter_and_rank_candidates` preserves structural diversity.
struct DiversitySignature {
    std::string coarse_archetype;
    std::string fine_signature;
};

DiversitySignature compute_diversity_signature(const ScheduleTree &candidate,
                                               const DAGInfo &dag,
                                               const Subgraph &sg,
                                               bool is_gpu) {
    const std::unordered_set<int> cut_sinks(sg.root_cut_func_indices.begin(),
                                            sg.root_cut_func_indices.end());

    int num_inline = 0;
    int num_sliding_window = 0;
    int num_tile_2d = 0;
    int num_strip_1d = 0;
    int num_internal_root = 0;
    int num_gpu_shared = 0;
    bool has_rfactor = false;
    bool has_atomic = false;
    bool has_compute_with = false;
    bool sink_has_2d_tile = false;
    bool sink_has_unroll = false;

    std::ostringstream fine;

    for (int f_idx : sg.func_indices) {
        if (f_idx < 0 || static_cast<size_t>(f_idx) >= dag.nodes.size()) {
            continue;
        }
        const FuncNode &node = dag.nodes[f_idx];
        const FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }

        const bool is_sink = node.is_structural_cut || node.is_output ||
                             cut_sinks.count(f_idx) || node.consumers.empty();

        fine << static_cast<int>(spec->placement) << ':'
             << static_cast<int>(spec->memory_type) << ':'
             << (spec->fold_storage.has_value() ? 1 : 0) << ';';

        if (!spec->compute_with_func.empty()) {
            has_compute_with = true;
        }
        for (const auto &st : spec->stages) {
            if (st.rfactor.enabled) {
                has_rfactor = true;
            }
            if (st.use_atomic) {
                has_atomic = true;
            }
        }

        if (spec->memory_type == MemoryType::GPUShared) {
            ++num_gpu_shared;
        }

        if (is_sink) {
            auto [tx, ty] = infer_tile_xy(node, *spec);
            (void)tx;
            if (ty > 1) {
                sink_has_2d_tile = true;
            }
            if (spec->unroll_factor > 1) {
                sink_has_unroll = true;
            }
            continue;
        }

        switch (spec->placement) {
        case PlacementKind::ComputeInline:
            ++num_inline;
            break;
        case PlacementKind::StoreAtComputeAt:
            ++num_sliding_window;
            break;
        case PlacementKind::ComputeAt: {
            auto [tx, ty] = infer_tile_xy(node, *spec);
            (void)tx;
            if (ty > 1 || spec->memory_type == MemoryType::GPUShared) {
                ++num_tile_2d;
            } else {
                ++num_strip_1d;
            }
            break;
        }
        case PlacementKind::ComputeRoot:
            ++num_internal_root;
            break;
        }
    }

    std::string coarse;
    if (is_gpu) {
        if (num_gpu_shared > 0) {
            coarse = "gpu_shared_fused";
        } else if (num_internal_root > 0) {
            coarse = "gpu_multi_kernel";
        } else if (num_tile_2d + num_strip_1d + num_sliding_window > 0) {
            coarse = "gpu_local_fused";
        } else if (num_inline > 0) {
            coarse = "gpu_inline_fused";
        } else {
            coarse = sink_has_unroll ? "gpu_single_unrolled" : "gpu_single_base";
        }
    } else {
        if (num_sliding_window > 0) {
            coarse = "cpu_sliding_window";
        } else if (num_tile_2d > 0) {
            coarse = "cpu_tile_fused_2d";
        } else if (num_strip_1d > 0) {
            coarse = "cpu_strip_fused_1d";
        } else if (num_internal_root > 0) {
            coarse = "cpu_conservative_root";
        } else if (num_inline > 0) {
            coarse = "cpu_all_inline";
        } else {
            coarse = sink_has_2d_tile ?
                         (sink_has_unroll ? "cpu_single_2d_unrolled" : "cpu_single_2d") :
                         "cpu_single_1d";
        }
    }

    if (has_rfactor) {
        coarse += "+rfactor";
    } else if (has_atomic) {
        coarse += "+atomic";
    }
    if (has_compute_with) {
        coarse += "+cwith";
    }

    fine << "|rf=" << (has_rfactor ? 1 : 0)
         << "|at=" << (has_atomic ? 1 : 0)
         << "|cw=" << (has_compute_with ? 1 : 0)
         << "|2d=" << (sink_has_2d_tile ? 1 : 0);

    return {coarse, fine.str()};
}

}  // namespace

PruneDecision evaluate_and_prune_subgraph(ScheduleTree &candidate,
                                          const DAGInfo &dag,
                                          const TraceReport &trace,
                                          int subgraph_id,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          uint64_t memory_limit_bytes,
                                          const PGASTuningConfig &tuning) {
    PruneDecision decision;
    Subgraph fallback_sg;
    const Subgraph *sg = resolve_subgraph(dag, subgraph_id, &fallback_sg);
    if (!sg || sg->func_indices.empty()) {
        return decision;
    }

    // Verify all subgraph Funcs exist in `candidate` and have legal basic placements.
    for (int f_idx : sg->func_indices) {
        if (f_idx < 0 || static_cast<size_t>(f_idx) >= dag.nodes.size()) {
            decision.feasible = false;
            decision.reject_reason = "Invalid Func index in subgraph";
            return decision;
        }
        const FuncNode &node = dag.nodes[f_idx];
        const FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            decision.feasible = false;
            decision.reject_reason = "Missing FuncScheduleSpec for '" + node.name + "'";
            return decision;
        }
        if (spec->placement == PlacementKind::ComputeInline &&
            (node.is_output || node.is_extern || node.stages.size() > 1)) {
            decision.feasible = false;
            decision.reject_reason = "Illegal ComputeInline on output, extern, or update Func '" + node.name + "'";
            return decision;
        }
    }

    const bool is_gpu = candidate_uses_gpu(candidate, *sg, dag, target);
    SubgraphFootprintPlan plan = compute_subgraph_footprints(candidate, dag, trace, *sg, hw);

    const PrunerTuningConfig &ptune = tuning.pruner;

    // Pre-populate all annotations so rejected candidates still carry diagnostic metrics.
    std::string ignored_reason;
    double initial_roofline_ns = 0.0;
    (void)evaluate_rule1_l1_and_gpu_shared(candidate, dag, *sg, plan, hw, is_gpu, &ignored_reason, ptune);
    (void)evaluate_rule2_l2_and_memory_limit(candidate, dag, *sg, plan, hw, is_gpu,
                                             memory_limit_bytes, &ignored_reason, ptune);
    const uint64_t page_sz = static_cast<uint64_t>(
        hw.cache_hierarchy.page_size_bytes > 0 ? hw.cache_hierarchy.page_size_bytes : 4096);
    for (int f_idx : sg->func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);
        if (spec->placement == PlacementKind::ComputeInline) {
            spec->est_tlb_pages = 0;
        } else if (spec->placement == PlacementKind::ComputeRoot) {
            spec->est_tlb_pages = compute_root_active_tlb_pages(
                f_idx, fp.tile_x, fp.tile_y, candidate, dag, *sg, plan, page_sz);
        } else {
            spec->est_tlb_pages = std::max<uint64_t>(1ULL, ceil_div(fp.alloc_bytes, page_sz));
        }
    }
    (void)evaluate_rule5_roofline_and_fusion_filter(candidate, dag, trace, *sg, plan, hw, is_gpu,
                                                    &initial_roofline_ns, &ignored_reason, ptune);
    decision.roofline_lower_bound_ns = initial_roofline_ns;

    // Enforce Equation 1: L1D / GPU Shared-Memory & Threadgroup Cap.
    if (!evaluate_rule1_l1_and_gpu_shared(candidate, dag, *sg, plan, hw, is_gpu,
                                          &decision.reject_reason, ptune)) {
        decision.feasible = false;
        return decision;
    }

    // Enforce Equation 2: Cluster-Shared L2 Cap & Peak Memory Limit.
    if (!evaluate_rule2_l2_and_memory_limit(candidate, dag, *sg, plan, hw, is_gpu,
                                            memory_limit_bytes, &decision.reject_reason, ptune)) {
        decision.feasible = false;
        return decision;
    }

    // Enforce Equation 3: Span-Aware TLB Page Thrashing Guard (with in-place repair).
    if (!evaluate_and_repair_rule3_tlb_pages(candidate, dag, *sg, plan, trace, hw, is_gpu,
                                             &decision.repaired_tlb, &decision.reject_reason, ptune)) {
        decision.feasible = false;
        return decision;
    }

    if (decision.repaired_tlb) {
        // Refresh L1D, L2, and Roofline annotations after in-place tile/channel repair.
        if (!evaluate_rule1_l1_and_gpu_shared(candidate, dag, *sg, plan, hw, is_gpu,
                                              &decision.reject_reason, ptune) ||
            !evaluate_rule2_l2_and_memory_limit(candidate, dag, *sg, plan, hw, is_gpu,
                                                memory_limit_bytes, &decision.reject_reason, ptune)) {
            decision.feasible = false;
            return decision;
        }
    }

    // Enforce Equation 4: Vector / Thread Register Pressure Unroll Cap.
    if (!evaluate_rule4_register_unroll_cap(candidate, dag, *sg, hw, is_gpu,
                                            &decision.reject_reason, ptune)) {
        decision.feasible = false;
        return decision;
    }

    // Enforce Equation 5: Recompute- & Fanout-Aware Roofline Lower-Bound Model & Root Filter.
    if (!evaluate_rule5_roofline_and_fusion_filter(candidate, dag, trace, *sg, plan, hw, is_gpu,
                                                   &decision.roofline_lower_bound_ns,
                                                   &decision.reject_reason, ptune)) {
        decision.feasible = false;
        return decision;
    }

    decision.feasible = true;
    return decision;
}

std::vector<ScheduleTree> filter_and_rank_candidates(std::vector<ScheduleTree> candidates,
                                                     const DAGInfo &dag,
                                                     const TraceReport &trace,
                                                     int subgraph_id,
                                                     const Target &target,
                                                     const HardwareProfile &hw,
                                                     int keep_top_k,
                                                     uint64_t memory_limit_bytes,
                                                     const PGASTuningConfig &tuning) {
    const int k = std::max(1, keep_top_k);
    Subgraph fallback_sg;
    const Subgraph *sg = resolve_subgraph(dag, subgraph_id, &fallback_sg);

    // Step 1: Deduplicate input candidates by structural AST hash before evaluation.
    std::vector<ScheduleTree> unique_inputs;
    unique_inputs.reserve(candidates.size());
    std::unordered_set<uint64_t> seen_input_hashes;
    for (auto &cand : candidates) {
        const uint64_t h = cand.structural_hash();
        if (seen_input_hashes.insert(h).second) {
            unique_inputs.push_back(std::move(cand));
        }
    }

    struct EvaluatedCandidate {
        ScheduleTree tree;
        uint64_t hash = 0;
        double roofline_ns = 0.0;
        DiversitySignature sig;
    };

    std::vector<EvaluatedCandidate> feasible;
    feasible.reserve(unique_inputs.size());
    std::map<uint64_t, size_t> feasible_by_hash;

    const ScheduleTree *least_violating_rejected = nullptr;
    double best_rejected_roofline_ns = std::numeric_limits<double>::infinity();

    // Step 2: Evaluate 5 physical pruning rules on each unique candidate.
    std::map<std::string, int> reject_hist;
    for (auto &cand : unique_inputs) {
        PruneDecision dec = evaluate_and_prune_subgraph(
            cand, dag, trace, subgraph_id, target, hw, memory_limit_bytes, tuning);

        if (!dec.feasible) {
            const std::string tag = dec.reject_reason.substr(0, dec.reject_reason.find(':'));
            reject_hist[tag]++;
            if (!least_violating_rejected || dec.roofline_lower_bound_ns < best_rejected_roofline_ns) {
                least_violating_rejected = &cand;
                best_rejected_roofline_ns = dec.roofline_lower_bound_ns;
            }
            continue;
        }

        // Re-hash after evaluation in case Rule 3 repaired TLB splits in-place.
        const uint64_t post_hash = cand.structural_hash();
        const bool is_gpu = sg ? candidate_uses_gpu(cand, *sg, dag, target) : target_uses_gpu(target);
        DiversitySignature sig = sg ?
                                     compute_diversity_signature(cand, dag, *sg, is_gpu) :
                                     DiversitySignature{"default", "default"};

        auto existing_it = feasible_by_hash.find(post_hash);
        if (existing_it == feasible_by_hash.end()) {
            feasible_by_hash[post_hash] = feasible.size();
            feasible.push_back(EvaluatedCandidate{
                std::move(cand), post_hash, dec.roofline_lower_bound_ns, std::move(sig)});
        } else if (dec.roofline_lower_bound_ns < feasible[existing_it->second].roofline_ns) {
            feasible[existing_it->second].tree = std::move(cand);
            feasible[existing_it->second].roofline_ns = dec.roofline_lower_bound_ns;
            feasible[existing_it->second].sig = std::move(sig);
        }
    }

    // Step 3: Guarantee non-empty diverse output if strict cache caps pruned all candidates
    // (e.g., wide multi-channel linear-system stages where 1 SIMD vector exceeds 0.75 * L1D).
    if (feasible.empty()) {
        aslog(1) << "ProfileGuided: strict cache bounds pruned all " << unique_inputs.size()
                 << " candidates in subgraph " << subgraph_id
                 << "; retaining top soft-bounded candidates + baseline.\n";
        std::vector<std::pair<double, ScheduleTree>> soft_pool;
        for (auto &cand : unique_inputs) {
            PruneDecision dec = evaluate_and_prune_subgraph(
                cand, dag, trace, subgraph_id, target, hw, memory_limit_bytes, tuning);
            if (dec.reject_reason.find("GPU") == std::string::npos &&
                dec.reject_reason.find("memory_limit") == std::string::npos &&
                dec.reject_reason.find("Illegal") == std::string::npos &&
                std::isfinite(dec.roofline_lower_bound_ns) &&
                dec.roofline_lower_bound_ns > 0.0) {
                soft_pool.emplace_back(dec.roofline_lower_bound_ns, std::move(cand));
            }
        }
        std::sort(soft_pool.begin(), soft_pool.end(),
                  [](const auto &a, const auto &b) { return a.first < b.first; });

        std::vector<ScheduleTree> fallback_out;
        const int keep_soft = std::min<int>(std::max(1, k - 1), static_cast<int>(soft_pool.size()));
        for (int i = 0; i < keep_soft; ++i) {
            fallback_out.push_back(std::move(soft_pool[static_cast<size_t>(i)].second));
        }
        ScheduleTree baseline = generate_baseline_schedule(dag, target, hw, tuning);
        if (!baseline.funcs.empty()) {
            (void)evaluate_and_prune_subgraph(
                baseline, dag, trace, subgraph_id, target, hw, memory_limit_bytes, tuning);
            fallback_out.push_back(std::move(baseline));
        }
        if (!fallback_out.empty()) {
            return fallback_out;
        }
        if (least_violating_rejected) {
            return {*least_violating_rejected};
        }
        return {generate_baseline_schedule(dag, target, hw, tuning)};
    }

    // Step 4: Sort ascending by Roofline lower-bound time with deterministic hash tie-breaking.
    std::sort(feasible.begin(), feasible.end(),
              [](const EvaluatedCandidate &a, const EvaluatedCandidate &b) {
                  if (a.roofline_ns != b.roofline_ns) {
                      return a.roofline_ns < b.roofline_ns;
                  }
                  return a.hash < b.hash;
              });

    if (static_cast<int>(feasible.size()) <= k) {
        std::vector<ScheduleTree> all_kept;
        all_kept.reserve(feasible.size());
        for (auto &ec : feasible) {
            all_kept.push_back(std::move(ec.tree));
        }
        return all_kept;
    }

    // Step 5: Select up to `k` candidates with structural placement diversity:
    //   Pass 1: Top Roofline representative from each coarse strategy archetype
    //           (Inline, SlidingWindow, 2D TileFused, 1D StripFused, ConservativeRoot / GPUShared vs MultiKernel).
    //   Pass 2: Top Roofline representative from distinct fine placement signatures (up to k / 2).
    //   Pass 3: Fill remaining slots strictly by Roofline rank.
    std::vector<bool> picked(feasible.size(), false);
    std::vector<size_t> selected_indices;
    selected_indices.reserve(static_cast<size_t>(k));

    std::unordered_set<std::string> seen_coarse;
    for (size_t i = 0; i < feasible.size() && static_cast<int>(selected_indices.size()) < k; ++i) {
        if (seen_coarse.insert(feasible[i].sig.coarse_archetype).second) {
            picked[i] = true;
            selected_indices.push_back(i);
        }
    }

    const int fine_diversity_cap = std::max(static_cast<int>(selected_indices.size()), k / 2);
    std::unordered_set<std::string> seen_fine;
    for (size_t idx : selected_indices) {
        seen_fine.insert(feasible[idx].sig.fine_signature);
    }
    for (size_t i = 0;
         i < feasible.size() && static_cast<int>(selected_indices.size()) < fine_diversity_cap;
         ++i) {
        if (!picked[i] && seen_fine.insert(feasible[i].sig.fine_signature).second) {
            picked[i] = true;
            selected_indices.push_back(i);
        }
    }

    for (size_t i = 0; i < feasible.size() && static_cast<int>(selected_indices.size()) < k; ++i) {
        if (!picked[i]) {
            picked[i] = true;
            selected_indices.push_back(i);
        }
    }

    // Keep Pass 1's diverse strategy archetypes at the front of the tournament so a tight
    // wall-clock budget evaluates SlidingWindow, 2D TileFused, StripFused, and ConservativeRoot
    // in the first rounds rather than burning all rounds on duplicate variants of one archetype!
    const size_t num_pass1 = seen_coarse.size();
    if (selected_indices.size() > num_pass1) {
        std::sort(selected_indices.begin() + static_cast<std::ptrdiff_t>(num_pass1),
                  selected_indices.end());
    }
    // Within Pass 1, prefer cache-fused archetypes (`sliding_window`, `tile_fused`, `strip_fused`,
    // `gpu_shared_fused`) ahead of all-root multi-pass baselines when within 1.85x Roofline LB
    // so tournament budgets always measure fused schedules before slow-to-compile all-root graphs.
    std::stable_sort(selected_indices.begin(),
                     selected_indices.begin() + static_cast<std::ptrdiff_t>(std::min(num_pass1, selected_indices.size())),
                     [&](size_t a, size_t b) {
                         const bool a_root = feasible[a].sig.coarse_archetype.find("conservative_root") != std::string::npos ||
                                             feasible[a].sig.coarse_archetype.find("multi_kernel") != std::string::npos;
                         const bool b_root = feasible[b].sig.coarse_archetype.find("conservative_root") != std::string::npos ||
                                             feasible[b].sig.coarse_archetype.find("multi_kernel") != std::string::npos;
                         if (a_root != b_root) {
                             const double faster = std::min(feasible[a].roofline_ns, feasible[b].roofline_ns);
                             const double slower = std::max(feasible[a].roofline_ns, feasible[b].roofline_ns);
                             if (slower <= tuning.pruner.fused_archetype_preference_ratio * std::max(1.0, faster)) {
                                 return !a_root;
                             }
                         }
                         return feasible[a].roofline_ns < feasible[b].roofline_ns;
                     });

    if (!reject_hist.empty()) {
        for (const auto &[rtag, cnt] : reject_hist) {
            aslog(2) << "ProfileGuided [Phase 2]: subgraph " << subgraph_id << " rejected " << cnt << " by " << rtag << "\n";
        }
    }

    std::vector<ScheduleTree> result;
    result.reserve(selected_indices.size());
    for (size_t pos = 0; pos < selected_indices.size(); ++pos) {
        size_t idx = selected_indices[pos];
        aslog(2) << "ProfileGuided [Phase 2]: subgraph " << subgraph_id << " cand #" << pos
                 << " archetype=" << feasible[idx].sig.coarse_archetype
                 << " roofline_ms=" << (feasible[idx].roofline_ns * 1e-6) << "\n";
        result.push_back(std::move(feasible[idx].tree));
    }
    return result;
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
