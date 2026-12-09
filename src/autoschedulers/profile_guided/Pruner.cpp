#include "Pruner.h"

#include "ASLog.h"
#include "Candidates.h"
#include "Helpers.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <sstream>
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
        pts = saturating_mul(pts, static_cast<uint64_t>((std::max)(int64_t{1}, b.extent_est)));
    }
    return (std::max)(uint64_t{1}, pts);
}

uint64_t estimated_root_bytes_u64(const FuncNode &node) {
    const uint64_t computed = saturating_mul(estimated_root_points_u64(node), bytes_per_point_u64(node));
    if (node.estimated_root_bytes > 0) {
        return (std::max)(static_cast<uint64_t>(node.estimated_root_bytes), uint64_t{1});
    }
    return (std::max)(uint64_t{1}, computed);
}

bool target_uses_gpu(const Target &target) {
    return target.has_gpu_feature() ||
           target.has_feature(Target::Vulkan) ||
           target.has_feature(Target::WebGPU);
}

// Returns true when `target` has GPU features or any Func in `sg` binds GPU loops/shared memory.
bool candidate_uses_gpu(const ScheduleTree &candidate,
                        const Subgraph &sg,
                        const FuncGraphInfo &dag,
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

// Propagates pure and reduction loop extents through `StageScheduleSpec` splits and fuses
// for `stage_idx`. Pure function; returns map from loop variable name to estimated extent.
std::map<std::string, uint64_t> compute_stage_var_extents(const FuncNode &node,
                                                          const FuncScheduleSpec &spec,
                                                          size_t stage_idx) {
    std::map<std::string, uint64_t> extents;
    if (stage_idx < node.stages.size()) {
        const StageAnalysis &sa = node.stages[stage_idx];
        for (const auto &d : sa.pure_dims) {
            extents[d.var] = static_cast<uint64_t>((std::max)(int64_t{1}, d.extent_est));
        }
        for (const auto &r : sa.rvars) {
            extents[r.var] = static_cast<uint64_t>((std::max)(int64_t{1}, r.extent_est));
        }
    }
    if (extents.empty()) {
        for (const auto &d : node.root_bounds) {
            extents[d.var] = static_cast<uint64_t>((std::max)(int64_t{1}, d.extent_est));
        }
    }
    for (const BoundExtentSpec &be : spec.bound_extents) {
        if (!be.dim_var.empty() && be.extent > 0) {
            auto it = extents.find(be.dim_var);
            if (it != extents.end()) {
                it->second = static_cast<uint64_t>(be.extent);
            }
        }
    }
    if (stage_idx >= spec.stages.size()) {
        return extents;
    }

    const StageScheduleSpec &ss = spec.stages[stage_idx];
    for (const auto &sp : ss.splits) {
        const uint64_t factor = static_cast<uint64_t>((std::max)(1, sp.factor));
        const auto it = extents.find(sp.old_var);
        const uint64_t parent_ext = (it != extents.end()) ? it->second : factor;
        extents[sp.inner_var] = factor;
        extents[sp.outer_var] = (std::max)(uint64_t{1}, ceil_div(parent_ext, factor));
    }
    for (const auto &fu : ss.fuses) {
        const uint64_t e1 = extents.count(fu.var1) ? extents[fu.var1] : 1ULL;
        const uint64_t e2 = extents.count(fu.var2) ? extents[fu.var2] : 1ULL;
        extents[fu.fused_var] = saturating_mul(e1, e2);
    }
    return extents;
}

// Infers effective spatial tile `(tx, ty)` in elements along dimensions 0 and 1, clamped
// to `node` root extents. Pure function.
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
                if (!sp.is_rvar && sp.old_var == x_var && sp.factor > 1) {
                    tx = (std::max)(tx, static_cast<uint64_t>(sp.factor));
                    break;
                }
            }
        }
        if (ty <= 1 && !y_var.empty()) {
            for (const auto &sp : s0.splits) {
                if (!sp.is_rvar && sp.old_var == y_var && sp.factor > 1) {
                    ty = (std::max)(ty, static_cast<uint64_t>(sp.factor));
                    break;
                }
            }
        }
    }

    tx = (std::min)(w, (std::max)(uint64_t{1}, tx));
    ty = (std::min)(h, (std::max)(uint64_t{1}, ty));
    return {tx, ty};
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

// Returns true when planar dimension `dim_var` (`d >= 2`) sits outside all spatial (`x`/`y`)
// tile loops in `host_spec.stages[0].reorder_vars`, keeping only 1 plane active per tile.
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

// Summarizes stencil spans, resampling ratios, and gather flags across all DAG edges
// from `producer` into `consumer`. Pure function.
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
        info.decim = (std::max)(info.decim, static_cast<uint64_t>((std::max)(1, e.decimation_factor)));
        info.is_downsample = info.is_downsample || e.is_downsample;
        info.is_upsample = info.is_upsample || e.is_upsample;
        info.has_gather = info.has_gather || e.has_data_dependent_gather;
        info.is_pointwise = info.is_pointwise && e.is_pointwise && sx == 1 && sy == 1;
        info.is_separable = info.is_separable && (e.is_separable_x || e.is_separable_y);
    }
    return info;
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
    if (cons_node.func.get_contents().defined() && !prod_node.root_bounds.empty()) {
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
        need_x = saturating_mul(cons_tx, edge.decim);
        need_y = saturating_mul(cons_ty, edge.decim);
    } else if (edge.is_upsample && edge.decim > 1) {
        need_x = ceil_div(cons_tx, edge.decim);
        need_y = ceil_div(cons_ty, edge.decim);
    }

    need_x = (std::min)(w_p, saturating_add(need_x, edge.span_x - 1));
    need_y = (std::min)(h_p, saturating_add(need_y, edge.span_y - 1));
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

struct PerFuncFootprint {
    int func_idx = -1;
    int root_host_idx = -1;  // Enclosing ComputeRoot Func index (self if ComputeRoot)
    uint64_t tile_x = 1;
    uint64_t tile_y = 1;
    uint64_t req_tx = 1;           // Required producer tile width per host tile
    uint64_t req_ty = 1;           // Required producer tile height per host tile
    std::vector<int64_t> req_box;  // Full-dimensional required box (reflecting RVar slicing)
    uint64_t max_cons_span_y = 1;  // Immediate stencil height demanded by consumers
    uint64_t alloc_bytes = 0;      // Per-thread allocated tile/ring-buffer bytes (ComputeAt/StoreAt)
    uint64_t active_l1_bytes = 0;  // Active inner-site bytes for this Func
    double recompute_rho = 1.0;    // Dynamic recompute multiplier (>= 1.0)
};

struct SubgraphFootprintPlan {
    std::map<int, PerFuncFootprint> by_func;
    std::vector<int> root_funcs;
};

// Walks `compute_at` / `store_at` parent links from `start_idx` up to its enclosing
// `ComputeRoot` host Func index in `dag`. Pure function.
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
    if (c_ext < 2 || c_ext > 4) {
        return 1.0;
    }
    const std::string &c_var = host_node.root_bounds[2].var;
    const StageScheduleSpec &s0 = host_spec.stages[0];

    std::unordered_map<std::string, uint64_t> c_factor_in_var;
    c_factor_in_var[c_var] = c_ext;
    for (const auto &sp : s0.splits) {
        const auto it = c_factor_in_var.find(sp.old_var);
        if (it != c_factor_in_var.end()) {
            const uint64_t f = static_cast<uint64_t>((std::max)(1, sp.factor));
            const uint64_t parent = it->second;
            c_factor_in_var.erase(it);
            c_factor_in_var[sp.inner_var] = (std::min)(parent, f);
            c_factor_in_var[sp.outer_var] = ceil_div(parent, f);
        }
    }
    for (const auto &fu : s0.fuses) {
        const uint64_t f1 = c_factor_in_var.count(fu.var1) ? c_factor_in_var[fu.var1] : 1ULL;
        const uint64_t f2 = c_factor_in_var.count(fu.var2) ? c_factor_in_var[fu.var2] : 1ULL;
        if (f1 > 1 || f2 > 1) {
            // Preserve pre-fuse `var1`/`var2` entries because `s0.reorder_vars` uses pre-fuse names.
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
        const auto cit = c_factor_in_var.find(rv[i]);
        if (cit != c_factor_in_var.end() && cit->second > 1) {
            prod = saturating_mul(prod, cit->second);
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

// Extracts active RVar step extents (`origin_rvar -> step_extent`) when `prod_spec` is
// `ComputeAt` an `RVar` loop of `cons_node`. Pure function.
std::map<std::string, int64_t> extract_fixed_rvars_for_consumer(const FuncNode &cons_node,
                                                                const FuncScheduleSpec *cons_spec,
                                                                const FuncScheduleSpec *prod_spec) {
    std::map<std::string, int64_t> fixed_rv;
    if (!cons_spec || !prod_spec || prod_spec->placement != PlacementKind::ComputeAt ||
        prod_spec->compute_at_func != cons_node.name || prod_spec->compute_at_var.empty()) {
        return fixed_rv;
    }
    for (const StageScheduleSpec &cst : cons_spec->stages) {
        SimulatedStage sim = simulate_stage_loops(cons_node, nullptr, cst);
        if (!sim.valid) {
            continue;
        }
        int match_k = -1;
        for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
            if (sim.inner_to_outer[k].var == prod_spec->compute_at_var) {
                match_k = k;
                break;
            }
        }
        if (match_k >= 0) {
            for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= match_k; --k) {
                const SimulatedLoop &sl = sim.inner_to_outer[k];
                if (sl.is_rvar && !sl.origin_rvar.empty()) {
                    fixed_rv[sl.origin_rvar] = sl.step_extent;
                }
            }
            break;
        }
    }
    return fixed_rv;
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
            taps = edge.is_separable ?
                       static_cast<double>(edge.span_x + edge.span_y - 1) :
                       static_cast<double>(saturating_mul(edge.span_x, edge.span_y));
        }
        const double pts_ratio =
            static_cast<double>(estimated_root_points_u64(cons_node)) /
            static_cast<double>((std::max)(uint64_t{1}, estimated_root_points_u64(node)));
        inline_rho_sum += cons_fp.recompute_rho * taps * pts_ratio;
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

// Computes the non-spatial extra-dimension extent (`d >= 2`) simultaneously live inside
// `alloc_anchor_var`, dividing out channel extent when hoisted outside the spatial tile.
uint64_t effective_unhoisted_extra_extent(const FuncNode &node,
                                          const PerFuncFootprint &fp,
                                          const FuncNode *host_node,
                                          const FuncScheduleSpec *host_spec,
                                          const std::string &alloc_anchor_var) {
    uint64_t eff_extra_ext = extra_dims_extent_u64(node);
    if (fp.req_box.size() >= 3) {
        uint64_t sliced_prod = 1ULL;
        for (size_t d = 2; d < fp.req_box.size(); ++d) {
            sliced_prod = saturating_mul(
                sliced_prod, static_cast<uint64_t>((std::max)(int64_t{1}, fp.req_box[d])));
        }
        eff_extra_ext = (std::min)(eff_extra_ext, sliced_prod);
    }
    if (!host_node || !host_spec || node.root_bounds.size() < 3 ||
        host_node->root_bounds.size() < 3 || alloc_anchor_var.empty() ||
        is_root_sentinel(alloc_anchor_var)) {
        return eff_extra_ext;
    }
    const std::string &hc_var = host_node->root_bounds[2].var;
    bool hc_at_or_outside_anchor =
        is_channel_hoisted_outside_spatial_tile(*host_node, *host_spec, hc_var);
    if (!hc_at_or_outside_anchor && !host_spec->stages.empty()) {
        for (const auto &fu : host_spec->stages[0].fuses) {
            if (fu.fused_var == alloc_anchor_var && (fu.var1 == hc_var || fu.var2 == hc_var)) {
                hc_at_or_outside_anchor = true;
                break;
            }
        }
    }
    if (hc_at_or_outside_anchor && dim_extent_u64(node, 2) == dim_extent_u64(*host_node, 2)) {
        eff_extra_ext = (std::max)(uint64_t{1},
                                   eff_extra_ext / (std::max)(uint64_t{1}, dim_extent_u64(node, 2)));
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
        alloc_x = align_up(alloc_x, static_cast<uint64_t>(spec.align_modulus));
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
        while (auto_fold_rows < warmup_rows && auto_fold_rows < 256ULL) {
            auto_fold_rows <<= 1;
        }
        alloc_y = (std::min)(alloc_y, auto_fold_rows);
    }

    double channel_recompute = 1.0;
    if (host.node && host.spec && host.node->root_bounds.size() >= 3 &&
        node.root_bounds.size() < host.node->root_bounds.size()) {
        channel_recompute = compute_outer_channel_recompute(*host.node, *host.spec, spec.compute_at_var);
    }

    const uint64_t row_bytes = saturating_mul(saturating_mul(alloc_x, eff_extra_ext), bpp);
    fp.alloc_bytes = saturating_mul(row_bytes, (std::max)(uint64_t{1}, alloc_y));

    const uint64_t active_rows =
        (std::min)((std::max)(uint64_t{1}, alloc_y), (std::max)(uint64_t{1}, fp.max_cons_span_y));
    const uint64_t active_x = spec.align_modulus > 1 ?
                                  align_up(fp.req_tx, static_cast<uint64_t>(spec.align_modulus)) :
                                  fp.req_tx;
    fp.active_l1_bytes = saturating_mul(
        saturating_mul(saturating_mul(active_x, active_rows), eff_extra_ext), bpp);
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
                bound_extra = saturating_mul(bound_extra, d_ext);
            }
        }
        if (has_bound_extra) {
            eff_extra_ext = (std::min)(eff_extra_ext, bound_extra);
        }
    }
    if (spec.align_modulus > 1) {
        alloc_x = align_up(alloc_x, static_cast<uint64_t>(spec.align_modulus));
    }
    if (spec.fold_storage.has_value() && spec.fold_storage->factor > 0) {
        alloc_y = (std::min)(alloc_y, static_cast<uint64_t>(spec.fold_storage->factor));
    }

    fp.alloc_bytes = saturating_mul(
        saturating_mul(saturating_mul(alloc_x, alloc_y), eff_extra_ext), bpp);
    if (!node.is_output) {
        fp.alloc_bytes = (std::min)(fp.alloc_bytes,
                                    saturating_mul(estimated_root_bytes_u64(node), 2ULL));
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
        fp.active_l1_bytes = saturating_mul(
            saturating_mul(saturating_mul(alloc_x, active_rows), eff_extra_ext), bpp);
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

// Propagates tile halos, sliding-window ring buffer sizes, and recompute multipliers in
// reverse topological order (consumers -> producers) across `sg`. Pure function.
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
                                fp.req_box[d] = (std::min)(fp.req_box[d], static_cast<int64_t>((std::max)(1, sp.factor)));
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
            const VirtualStageSpec *wrap_edge = nullptr;
            for (const VirtualStageSpec &vn : spec->virtual_nodes) {
                if (vn.kind == VirtualNodeKind::WrapEdge) {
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
            effective_unhoisted_extra_extent(node, fp, host.node, host.spec, alloc_anchor_var);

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

// Collects non-inlined leaf producer boxes `(need_x, need_y)` and external input bytes
// read at `consumer_idx`'s inner loop, walking transitively through `ComputeInline` producers.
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
    for (const auto &arg : dag.inferred_args) {
        if (arg.is_input() && arg.is_buffer()) {
            in_bpp += static_cast<uint64_t>((std::max)(1, arg.type.bytes()));
        }
    }
    if (in_bpp == 0) {
        in_bpp = bytes_per_point_u64(cnode);
    }
    const uint64_t ext_bytes = saturating_mul(
        saturating_mul(saturating_mul(curr_tx, curr_ty), extra_dims_extent_u64(cnode)), in_bpp);
    *external_input_tile_bytes = saturating_add(*external_input_tile_bytes, ext_bytes);
}

// Estimates the active inner-loop L1D working-set footprint (in bytes) of `ComputeRoot`
// stage `root_idx` over an `(eval_tx, eval_ty)` sub-tile. Pure function.
uint64_t compute_root_inner_l1_bytes(int root_idx,
                                     uint64_t eval_tx,
                                     uint64_t eval_ty,
                                     const ScheduleTree &candidate,
                                     const FuncGraphInfo &dag,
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
    const std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    std::unordered_set<int> counted_producers;

    for (const auto &[p_idx, box] : leaf_boxes) {
        const FuncNode &pnode = dag.nodes[p_idx];
        const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
        if (sg_set.count(p_idx) && pspec && pspec->placement == PlacementKind::StoreAtComputeAt &&
            plan.by_func.count(p_idx)) {
            total_l1 = saturating_add(total_l1, plan.by_func.at(p_idx).active_l1_bytes);
        } else {
            uint64_t p_bytes = saturating_mul(
                saturating_mul(saturating_mul(box.first, box.second), extra_dims_extent_u64(pnode)),
                bytes_per_point_u64(pnode));
            p_bytes = (std::min)(p_bytes, estimated_root_bytes_u64(pnode));
            total_l1 = saturating_add(total_l1, p_bytes);
        }
        counted_producers.insert(p_idx);
    }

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

// Verifies that every stage of non-inlined GPU Func `node` binds at most `max_threads`
// threads per threadgroup across `GPUThread` and `GPULane` loops. Writes `reject_reason` on failure.
bool check_gpu_func_threadgroup_cap(const FuncNode &node,
                                    const FuncScheduleSpec &spec,
                                    const PerFuncFootprint &fp,
                                    uint64_t max_threads,
                                    std::string *reject_reason) {
    const size_t num_stages = (std::max)(size_t{1}, spec.stages.size());
    for (size_t s = 0; s < num_stages; ++s) {
        if (s >= spec.stages.size()) {
            break;
        }
        const auto var_extents = compute_stage_var_extents(node, spec, s);
        uint64_t threads_product = 1ULL;
        bool has_thread_binding = false;
        for (const auto &b : spec.stages[s].bindings) {
            if (b.annotation != LoopAnnotation::GPUThread &&
                b.annotation != LoopAnnotation::GPULane) {
                continue;
            }
            has_thread_binding = true;
            uint64_t ext = 1ULL;
            const auto it = var_extents.find(b.var);
            if (it != var_extents.end()) {
                ext = it->second;
            } else if (b.var.find('x') != std::string::npos) {
                ext = fp.tile_x;
            } else if (b.var.find('y') != std::string::npos) {
                ext = fp.tile_y;
            }
            threads_product = saturating_mul(threads_product, (std::max)(uint64_t{1}, ext));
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
    return true;
}

// Enforces Equation 1 on GPU candidates: threadgroup thread-count bound and per-kernel
// `GPUShared` memory bound, while annotating `spec->est_l1_bytes`.
bool evaluate_gpu_shared_working_set(ScheduleTree &candidate,
                                     const FuncGraphInfo &dag,
                                     const Subgraph &sg,
                                     const SubgraphFootprintPlan &plan,
                                     const HardwareProfile &hw,
                                     std::string *reject_reason) {
    const uint64_t shared_limit = hw.gpu.threadgroup_memory_bytes > 0 ?
                                      hw.gpu.threadgroup_memory_bytes :
                                      49152ULL;
    const uint64_t max_threads = static_cast<uint64_t>(
        hw.gpu.max_threads_per_threadgroup > 0 ? hw.gpu.max_threads_per_threadgroup : 1024);

    const int total_nodes = static_cast<int>(dag.nodes.size());
    std::map<int, std::vector<uint64_t>> live_shared_steps_per_kernel;
    auto add_live_shared = [&](int kernel_idx, int birth_step, int death_step, uint64_t bytes) {
        if (bytes == 0 || total_nodes <= 0) {
            return;
        }
        const uint64_t aligned = (bytes + 15ULL) & ~uint64_t{15};
        auto &steps = live_shared_steps_per_kernel[kernel_idx];
        if (steps.empty()) {
            steps.assign(static_cast<size_t>(total_nodes), 0);
        }
        const int lo = std::clamp((std::min)(birth_step, death_step), 0, total_nodes - 1);
        const int hi = std::clamp((std::max)(birth_step, death_step), 0, total_nodes - 1);
        for (int s = lo; s <= hi; ++s) {
            steps[static_cast<size_t>(s)] = saturating_add(steps[static_cast<size_t>(s)], aligned);
        }
    };
    auto block_step_in_kernel = [&](int c_idx, int kernel_idx) -> int {
        int cur = c_idx;
        for (int hop = 0; hop < 16 && cur >= 0 && cur < total_nodes; ++hop) {
            if (cur == kernel_idx) {
                return kernel_idx;
            }
            const FuncScheduleSpec *cs = find_spec(candidate, dag.nodes[static_cast<size_t>(cur)]);
            if (!cs || (cs->placement != PlacementKind::ComputeAt &&
                        cs->placement != PlacementKind::StoreAtComputeAt)) {
                return kernel_idx;
            }
            if (kernel_idx >= 0 && kernel_idx < total_nodes &&
                cs->compute_at_func == dag.nodes[static_cast<size_t>(kernel_idx)].name &&
                cs->memory_type == MemoryType::GPUShared) {
                return cur;
            }
            const FuncNode *hn = dag.find_node(cs->compute_at_func);
            if (!hn) {
                return kernel_idx;
            }
            cur = hn->topo_index;
        }
        return kernel_idx;
    };

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);

        if (spec->placement != PlacementKind::ComputeInline &&
            !check_gpu_func_threadgroup_cap(node, *spec, fp, max_threads, reject_reason)) {
            return false;
        }

        for (const VirtualStageSpec &vn : spec->virtual_nodes) {
            if (vn.kind == VirtualNodeKind::WrapEdge && vn.est_bytes > 0 &&
                (vn.memory_type == MemoryType::GPUShared ||
                 vn.memory_type == MemoryType::GPUSharedAsync)) {
                int cons_kernel = fp.root_host_idx;
                int birth = f_idx;
                int death = cons_kernel >= 0 ? cons_kernel : f_idx;
                if (const FuncNode *an = dag.find_node(vn.effective_anchor_func())) {
                    cons_kernel = resolve_root_host_index(an->topo_index, candidate, dag);
                    birth = (spec->placement == PlacementKind::ComputeInline ||
                             spec->placement == PlacementKind::ComputeRoot) ?
                                an->topo_index :
                                f_idx;
                    death = block_step_in_kernel(an->topo_index, cons_kernel);
                } else if (!vn.consumer_funcs.empty()) {
                    if (const FuncNode *cn = dag.find_node(vn.consumer_funcs[0])) {
                        cons_kernel = resolve_root_host_index(cn->topo_index, candidate, dag);
                        birth = block_step_in_kernel(cn->topo_index, cons_kernel);
                        death = birth;
                    }
                }
                add_live_shared(cons_kernel, birth, death, vn.est_bytes);
            }
        }

        if (spec->memory_type == MemoryType::GPUShared &&
            spec->placement != PlacementKind::ComputeInline) {
            const uint64_t shmem =
                fp.alloc_bytes > 0 ?
                    fp.alloc_bytes :
                    saturating_mul(saturating_mul(fp.req_tx, fp.req_ty),
                                   saturating_mul(extra_dims_extent_u64(node), bytes_per_point_u64(node)));
            spec->est_l1_bytes = shmem;
            int death_step = f_idx;
            for (const auto &[c_idx, _] : collect_effective_read_sites(dag, candidate, f_idx)) {
                if (resolve_root_host_index(c_idx, candidate, dag) == fp.root_host_idx) {
                    death_step = (std::max)(death_step, block_step_in_kernel(c_idx, fp.root_host_idx));
                }
            }
            add_live_shared(fp.root_host_idx, f_idx, death_step, shmem);
        } else if (spec->placement == PlacementKind::ComputeRoot) {
            spec->est_l1_bytes =
                compute_root_inner_l1_bytes(f_idx, fp.tile_x, fp.tile_y, candidate, dag, sg, plan);
        } else {
            spec->est_l1_bytes = fp.active_l1_bytes;
        }
    }

    for (const auto &[kernel_idx, steps] : live_shared_steps_per_kernel) {
        uint64_t total_shared = 0;
        for (uint64_t v : steps) {
            total_shared = (std::max)(total_shared, v);
        }
        if (total_shared > shared_limit) {
            const std::string kname =
                (kernel_idx >= 0 && static_cast<size_t>(kernel_idx) < dag.nodes.size()) ?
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

// Enforces Equation 1 on CPU candidates: Stack allocation cap, inner `xo` subtile L1D cap,
// and `ComputeRoot` inner scanline/unrolled-row working-set cap (with single-row soft grace),
// while annotating `spec->est_l1_bytes`.
bool evaluate_cpu_l1_working_set(ScheduleTree &candidate,
                                 const FuncGraphInfo &dag,
                                 const Subgraph &sg,
                                 const SubgraphFootprintPlan &plan,
                                 const HardwareProfile &hw,
                                 std::string *reject_reason,
                                 const PrunerTuningConfig &ptune) {
    const uint64_t l1d_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                   hw.cache_hierarchy.l1d_bytes_per_core :
                                   32768ULL;
    const uint64_t l1d_budget =
        static_cast<uint64_t>(ptune.l1d_utilization_cap * static_cast<double>(l1d_bytes));
    const uint64_t thread_stack = hw.core_topology.thread_stack_bytes > 0 ?
                                      hw.core_topology.thread_stack_bytes :
                                      1048576ULL;
    const uint64_t os_stack_limit = (std::max)(uint64_t{4096}, thread_stack / 16ULL);
    const uint64_t stack_limit = (std::min)({l1d_budget, ptune.stack_hard_cap_bytes, os_stack_limit});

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
                spec->memory_type = MemoryType::Auto;
                spec->hoist_storage = true;
            }
            const bool is_inner_xo = (spec->compute_at_var.find("xo") != std::string::npos);
            if (spec->placement == PlacementKind::ComputeAt && is_inner_xo &&
                fp.active_l1_bytes > l1d_budget) {
                std::ostringstream oss;
                oss << "Rule 1 (CPU L1D cap): inner ComputeAt tile for '" << node.name
                    << "' requires " << fp.active_l1_bytes << " B > 0.75 * L1D ("
                    << l1d_budget << " B)";
                *reject_reason = oss.str();
                return false;
            }
            continue;
        }

        uint64_t inner_eval_ty = 1ULL;
        if (!spec->stages.empty()) {
            for (const auto &b : spec->stages[0].bindings) {
                if (b.annotation == LoopAnnotation::Unroll && b.var.find("yi") != std::string::npos) {
                    inner_eval_ty = (std::min)(fp.tile_y, uint64_t{8});
                    break;
                }
            }
        }
        const uint64_t nat_lanes_root =
            static_cast<uint64_t>((std::max)(1, hw.simd.natural_lanes(primary_type(node))));
        const uint64_t inner_eval_tx = (std::min)(fp.tile_x, nat_lanes_root * uint64_t{4});
        const uint64_t ws_l1 = compute_root_inner_l1_bytes(
            f_idx, (std::max)(uint64_t{1}, inner_eval_tx), inner_eval_ty, candidate, dag, sg, plan);
        spec->est_l1_bytes = ws_l1;

        uint64_t effective_l1_limit = l1d_budget;
        if (inner_eval_ty == 1) {
            // Soft grace when Ty == 1 prevents false rejection of irreducible wide scanlines.
            const uint64_t min_tx = (std::min)(inner_eval_tx, nat_lanes_root * uint64_t{2});
            const uint64_t min_row_ws = compute_root_inner_l1_bytes(
                f_idx, (std::max)(uint64_t{1}, min_tx), uint64_t{1}, candidate, dag, sg, plan);
            effective_l1_limit =
                (std::max)(l1d_budget, saturating_add(min_row_ws, l1d_bytes / uint64_t{2}));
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

// Equation 1: L1D (CPU) / Shared-Memory & Threadgroup (GPU) Inner Working-Set Cap.
bool evaluate_l1_and_gpu_shared(ScheduleTree &candidate,
                                const FuncGraphInfo &dag,
                                const Subgraph &sg,
                                const SubgraphFootprintPlan &plan,
                                const HardwareProfile &hw,
                                bool is_gpu,
                                std::string *reject_reason,
                                const PrunerTuningConfig &ptune = PrunerTuningConfig{}) {
    if (is_gpu) {
        return evaluate_gpu_shared_working_set(candidate, dag, sg, plan, hw, reject_reason);
    }
    return evaluate_cpu_l1_working_set(candidate, dag, sg, plan, hw, reject_reason, ptune);
}

// Estimates the product of outer parallel (CPU) or `GPUBlock` (GPU) loop trip counts on
// stage 0 of `node`. Pure function.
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
        const auto it = var_extents.find(b.var);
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
            ext = (std::max)(uint64_t{1}, ceil_div(h, ty));
        }
        trips = saturating_mul(trips, (std::max)(uint64_t{1}, ext));
    }
    return found ? (std::max)(uint64_t{1}, trips) : 1ULL;
}

struct SubgraphL2Accounting {
    std::map<int, uint64_t> nested_l2_per_root;
    std::map<int, uint64_t> nested_heap_per_root;
    uint64_t total_root_alloc_bytes = 0;
};

// Annotates `est_l2_bytes` on non-root Funcs in `sg` and aggregates per-root nested L2/heap
// footprints plus total `ComputeRoot` and `.rfactor()` buffer allocations.
SubgraphL2Accounting accumulate_subgraph_l2_footprints(ScheduleTree &candidate,
                                                       const FuncGraphInfo &dag,
                                                       const Subgraph &sg,
                                                       const SubgraphFootprintPlan &plan,
                                                       bool is_gpu) {
    SubgraphL2Accounting acc;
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
                acc.nested_l2_per_root[fp.root_host_idx] =
                    saturating_add(acc.nested_l2_per_root[fp.root_host_idx], fp.alloc_bytes);
                if (spec->memory_type != MemoryType::Stack &&
                    spec->memory_type != MemoryType::Register &&
                    spec->memory_type != MemoryType::GPUShared) {
                    acc.nested_heap_per_root[fp.root_host_idx] =
                        saturating_add(acc.nested_heap_per_root[fp.root_host_idx], fp.alloc_bytes);
                }
            }
            continue;
        }

        if (!node.is_output) {
            acc.total_root_alloc_bytes =
                saturating_add(acc.total_root_alloc_bytes, estimated_root_bytes_u64(node));
        }
        for (const auto &st : spec->stages) {
            if (st.rfactor.enabled) {
                const uint64_t rf_factor = static_cast<uint64_t>((std::max)(1, st.rfactor.factor));
                acc.total_root_alloc_bytes = saturating_add(
                    acc.total_root_alloc_bytes,
                    saturating_mul(estimated_root_bytes_u64(node), rf_factor));
            }
        }
    }
    return acc;
}

// Equation 2: Cluster-Shared L2 Line/Tile-Buffer Cap & Peak Memory Limit.
// Annotates `est_l2_bytes` on `ComputeRoot` Funcs and rejects schedules exceeding per-thread
// shared-L2 capacity or `memory_limit_bytes` (when > 0).
bool evaluate_l2_and_memory_limit(ScheduleTree &candidate,
                                  const FuncGraphInfo &dag,
                                  const Subgraph &sg,
                                  const SubgraphFootprintPlan &plan,
                                  const HardwareProfile &hw,
                                  bool is_gpu,
                                  uint64_t memory_limit_bytes,
                                  std::string *reject_reason,
                                  const PrunerTuningConfig &ptune = PrunerTuningConfig{}) {
    const int smt = (std::max)(1, hw.core_topology.smt_threads_per_core);
    const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                  (std::max)(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                  1;
    const uint64_t n_shared_threads = static_cast<uint64_t>(cluster_cores * smt);
    const uint64_t l2_capacity = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                     hw.cache_hierarchy.l2_bytes_per_core :
                                     1048576ULL;
    const double effective_sharers =
        static_cast<double>(cluster_cores) * (smt > 1 ? ptune.l2_smt_contention_factor : 1.0);
    const uint64_t l2_budget_per_thread = (std::max)(uint64_t{1},
                                                     static_cast<uint64_t>((ptune.l2_utilization_cap * static_cast<double>(l2_capacity)) /
                                                                           (std::max)(1e-3, effective_sharers)));

    SubgraphL2Accounting acc = accumulate_subgraph_l2_footprints(candidate, dag, sg, plan, is_gpu);

    uint64_t max_concurrent_thread_heap_bytes = 0;
    const uint64_t eff_threads = static_cast<uint64_t>((std::max)(1, hw.core_topology.effective_threads()));

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement != PlacementKind::ComputeRoot) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);
        const uint64_t nested_l2 = acc.nested_l2_per_root[f_idx];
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
        const uint64_t active_workers = is_gpu ? 1ULL : (std::min)(par_trips, eff_threads);
        const uint64_t root_thread_heap = saturating_mul(active_workers, acc.nested_heap_per_root[f_idx]);
        max_concurrent_thread_heap_bytes = (std::max)(max_concurrent_thread_heap_bytes, root_thread_heap);
    }

    if (!is_gpu) {
        for (const auto &[host_idx, nested_l2] : acc.nested_l2_per_root) {
            (void)host_idx;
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
        const uint64_t peak_bytes =
            saturating_add(acc.total_root_alloc_bytes, max_concurrent_thread_heap_bytes);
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

// Computes the exact active TLB page count across `ps.active_planes`:
//   Pages_plane = min(ceil((RowStrideBytes * ActiveRows) / page_size),
//                     ActiveRows * (ceil(TileSpanBytes / page_size) + 1))
uint64_t compute_plane_pages(const PlanePageSpec &ps, uint64_t page_size_bytes) {
    const uint64_t page_sz = (std::max)(uint64_t{1}, page_size_bytes);
    const uint64_t rows = (std::max)(uint64_t{1}, ps.active_rows);
    const uint64_t span_bytes = (std::max)(uint64_t{1}, ps.tile_span_bytes);
    const uint64_t stride_bytes = (std::max)(span_bytes, ps.row_stride_bytes);

    const uint64_t contiguous_bound = ceil_div(saturating_mul(stride_bytes, rows), page_sz);
    const uint64_t strided_bound = saturating_mul(rows, saturating_add(ceil_div(span_bytes, page_sz), 1ULL));
    const uint64_t pages_per_plane = (std::min)(contiguous_bound, strided_bound);
    return saturating_mul((std::max)(uint64_t{1}, ps.active_planes), pages_per_plane);
}

// Builds the stride, tile-span, active-row, and active-plane descriptor for `buf_node`
// when accessed over `(active_tx, active_ty)` inside `host_node`. Pure function.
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
    const uint64_t num_tuple = static_cast<uint64_t>((std::max)(1, buf_node.num_tuple_elements));
    const uint64_t bpp_per_tuple = (std::max)(uint64_t{1}, bytes_per_point_u64(buf_node) / num_tuple);

    bool interleaved = false;
    uint64_t interleaved_channels = 1ULL;
    uint64_t planar_channels = 1ULL;

    if (buf_node.root_bounds.size() >= 3) {
        const std::string &c_var = buf_node.root_bounds[2].var;
        const uint64_t c_ext = dim_extent_u64(buf_node, 2);
        if (buf_spec && !buf_spec->storage_order.empty() && buf_spec->storage_order[0] == c_var) {
            interleaved = true;
            interleaved_channels = c_ext;
        } else {
            const std::string host_c_var =
                host_node.root_bounds.size() >= 3 ? host_node.root_bounds[2].var : "";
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

    const uint64_t pixel_stride_bytes =
        interleaved ? saturating_mul(bpp_per_tuple, interleaved_channels) : bpp_per_tuple;
    ps.row_stride_bytes = saturating_mul(w, pixel_stride_bytes);
    ps.tile_span_bytes = saturating_mul((std::min)(w, (std::max)(uint64_t{1}, active_tx)),
                                        pixel_stride_bytes);
    ps.active_rows = (std::min)(h, (std::max)(uint64_t{1}, active_ty));
    ps.active_planes = saturating_mul(num_tuple, planar_channels);
    return ps;
}

// Estimates active TLB pages touched by external `ImageParam`/input buffers when `rnode`
// has no internal Func producers. Pure function.
uint64_t compute_external_input_tlb_pages(const FuncNode &rnode,
                                          const FuncScheduleSpec &rspec,
                                          const FuncGraphInfo &dag,
                                          uint64_t eval_tx,
                                          uint64_t eval_ty,
                                          bool host_has_reduction,
                                          uint64_t ext_tile_bytes,
                                          const PlanePageSpec &out_ps,
                                          uint64_t page_size_bytes) {
    uint64_t ext_pages = 0;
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
                if (const auto ce = as_const_int(be[0].extent)) {
                    arg_w = static_cast<uint64_t>((std::max)(int64_t{1}, *ce));
                }
            }
            if (be.size() >= 2) {
                if (const auto ce = as_const_int(be[1].extent)) {
                    arg_h = static_cast<uint64_t>((std::max)(int64_t{1}, *ce));
                }
            }
            for (size_t d = 2; d < be.size(); ++d) {
                if (const auto ce = as_const_int(be[d].extent)) {
                    arg_planes = saturating_mul(
                        arg_planes, static_cast<uint64_t>((std::max)(int64_t{1}, *ce)));
                }
            }
        } else if (arg.dimensions >= 3) {
            arg_planes = extra_dims_extent_u64(rnode);
        }

        if (!host_has_reduction && rnode.root_bounds.size() >= 3 &&
            is_channel_hoisted_outside_spatial_tile(rnode, rspec, rnode.root_bounds[2].var) &&
            arg_planes == dim_extent_u64(rnode, 2)) {
            arg_planes = 1ULL;
        }

        const uint64_t elem_b = static_cast<uint64_t>((std::max)(1, arg.type.bytes()));
        PlanePageSpec arg_ps;
        arg_ps.row_stride_bytes = saturating_mul(arg_w, elem_b);
        arg_ps.tile_span_bytes = saturating_mul((std::min)(arg_w, eval_tx), elem_b);
        arg_ps.active_rows = (std::min)(arg_h, eval_ty);
        arg_ps.active_planes = arg_planes;
        ext_pages = saturating_add(ext_pages, compute_plane_pages(arg_ps, page_size_bytes));
    }

    if (!added_inferred && ext_tile_bytes > 0) {
        ext_pages = saturating_add(ext_pages, compute_plane_pages(out_ps, page_size_bytes));
    }
    return ext_pages;
}

// Computes total active TLB pages touched per `(eval_tx, eval_ty)` tile of `ComputeRoot`
// Func `root_idx` across output planes, upstream Func buffers, and external input buffers.
uint64_t compute_root_active_tlb_pages(int root_idx,
                                       uint64_t eval_tx,
                                       uint64_t eval_ty,
                                       const ScheduleTree &candidate,
                                       const FuncGraphInfo &dag,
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

    const PlanePageSpec out_ps = build_buffer_plane_spec(
        rnode, rspec, eval_tx, eval_ty, /*packed_stride_elems=*/0,
        rnode, *rspec, /*host_has_reduction=*/false);
    uint64_t active_pages = compute_plane_pages(out_ps, page_size_bytes);

    std::map<int, std::pair<uint64_t, uint64_t>> leaf_boxes;
    uint64_t ext_tile_bytes = 0;
    std::unordered_set<int> visited;
    collect_active_read_leaves(root_idx, eval_tx, eval_ty, candidate, dag,
                               &leaf_boxes, &ext_tile_bytes, &visited);

    const std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    for (const auto &[p_idx, box] : leaf_boxes) {
        const FuncNode &pnode = dag.nodes[p_idx];
        const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
        const bool is_local_buf = sg_set.count(p_idx) && pspec &&
                                  (pspec->placement == PlacementKind::ComputeAt ||
                                   pspec->placement == PlacementKind::StoreAtComputeAt);
        if (is_local_buf && plan.by_func.count(p_idx)) {
            const PerFuncFootprint &pfp = plan.by_func.at(p_idx);
            active_pages = saturating_add(active_pages, ceil_div(pfp.alloc_bytes, page_size_bytes));
        } else {
            const PlanePageSpec in_ps = build_buffer_plane_spec(
                pnode, pspec, box.first, box.second, /*packed_stride_elems=*/0,
                rnode, *rspec, host_has_reduction);
            active_pages = saturating_add(active_pages, compute_plane_pages(in_ps, page_size_bytes));
        }
    }

    if (leaf_boxes.empty()) {
        active_pages = saturating_add(
            active_pages,
            compute_external_input_tlb_pages(
                rnode, *rspec, dag, eval_tx, eval_ty, host_has_reduction,
                ext_tile_bytes, out_ps, page_size_bytes));
    }

    return active_pages;
}

// Annotates `est_tlb_pages` on every Func in `sg` from `plan`. Mutates `candidate` in place.
void annotate_subgraph_tlb_pages(ScheduleTree &candidate,
                                 const FuncGraphInfo &dag,
                                 const Subgraph &sg,
                                 const SubgraphFootprintPlan &plan,
                                 uint64_t page_size_bytes) {
    for (int f_idx : sg.func_indices) {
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
                f_idx, fp.tile_x, fp.tile_y, candidate, dag, sg, plan, page_size_bytes);
        } else {
            spec->est_tlb_pages = (std::max)(uint64_t{1}, ceil_div(fp.alloc_bytes, page_size_bytes));
        }
    }
}

int min_child_split_factor(const StageScheduleSpec &st, const std::string &var_name) {
    int min_f = 1;
    for (const auto &sp : st.splits) {
        if (sp.old_var == var_name) {
            min_f = (std::max)(min_f, sp.factor);
        }
    }
    return min_f;
}

// Shrinks non-vectorized outer split factors on `dim_index` toward `new_factor`, respecting
// nested child split factors. Mutates `spec` in place; returns true if legal/updated.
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
    const std::string &dim_var = node.root_bounds[dim_index].var;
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
            if (sp.is_rvar || sp.old_var != dim_var || vec_vars.count(sp.inner_var)) {
                continue;
            }
            had_matching_split = true;
            const int min_legal = (std::max)(1, min_child_split_factor(st, sp.inner_var));
            const int clamped_factor = (std::max)(min_legal, new_factor);
            if ((sp.factor == old_factor || sp.factor > clamped_factor) &&
                clamped_factor < sp.factor) {
                sp.factor = clamped_factor;
                updated_any = true;
                break;
            }
        }
    }
    return !had_matching_split || updated_any;
}

// Hoists a planar channel variable (`d == 2`) to outermost position in `reorder_vars` across
// stages of `spec` to cut active TLB planes per tile.
// Intent & outcome: When `Tiling` splits a small channel axis at full extent `(co, ci, c_ext)`
// for inner unrolling, the channel stays innermost and multiplies active TLB pages by `c_ext`.
// Lifting either an unsplit/unfused channel or a trivial full-extent channel split to the outermost
// loop reduces active planar TLB pages by `c_ext`x while preserving the spatial tile shape.
bool try_hoist_planar_channel_loop(FuncScheduleSpec &spec, const FuncNode &node) {
    if (node.root_bounds.size() < 3 || spec.stages.empty()) {
        return false;
    }
    const std::string &c_var = node.root_bounds[2].var;
    const uint64_t c_ext = dim_extent_u64(node, 2);
    if (c_ext <= 1 || is_channel_hoisted_outside_spatial_tile(node, spec, c_var)) {
        return false;
    }

    bool changed = false;
    for (auto &st : spec.stages) {
        // Check if `c_var` is fused or has a non-trivial partial split.
        bool fused = false;
        for (const auto &fu : st.fuses) {
            if (fu.var1 == c_var || fu.var2 == c_var || fu.fused_var == c_var) {
                fused = true;
                break;
            }
        }
        if (fused) {
            continue;
        }

        int full_split_idx = -1;
        bool complex_split = false;
        for (size_t si = 0; si < st.splits.size(); ++si) {
            const auto &sp = st.splits[si];
            if (sp.old_var == c_var || sp.outer_var == c_var || sp.inner_var == c_var) {
                if (sp.old_var == c_var && static_cast<uint64_t>(sp.factor) >= c_ext &&
                    full_split_idx < 0) {
                    full_split_idx = static_cast<int>(si);
                } else {
                    complex_split = true;
                    break;
                }
            }
        }
        if (complex_split) {
            continue;
        }

        if (full_split_idx >= 0) {
            const std::string co = st.splits[full_split_idx].outer_var;
            const std::string ci = st.splits[full_split_idx].inner_var;
            // Only rewrite when `co`/`ci` are not referenced by downstream splits/fuses.
            bool ref_elsewhere = false;
            for (size_t si = 0; si < st.splits.size(); ++si) {
                if (static_cast<int>(si) != full_split_idx &&
                    (st.splits[si].old_var == co || st.splits[si].old_var == ci)) {
                    ref_elsewhere = true;
                    break;
                }
            }
            for (const auto &fu : st.fuses) {
                if (fu.var1 == co || fu.var2 == co || fu.var1 == ci || fu.var2 == ci) {
                    ref_elsewhere = true;
                    break;
                }
            }
            if (ref_elsewhere) {
                continue;
            }
            bool co_was_parallel = false;
            for (const LoopBinding &b : st.bindings) {
                if (b.var == co && b.annotation == LoopAnnotation::Parallel) {
                    co_was_parallel = true;
                    break;
                }
            }
            st.splits.erase(st.splits.begin() + full_split_idx);
            st.bindings.erase(
                std::remove_if(st.bindings.begin(), st.bindings.end(),
                               [&](const LoopBinding &b) { return b.var == co || b.var == ci; }),
                st.bindings.end());
            st.reorder_vars.erase(
                std::remove_if(st.reorder_vars.begin(), st.reorder_vars.end(),
                               [&](const std::string &v) { return v == co || v == ci; }),
                st.reorder_vars.end());
            if (co_was_parallel && !st.reorder_vars.empty()) {
                const std::string &outer_spatial = st.reorder_vars.back();
                const bool has_par = std::any_of(
                    st.bindings.begin(), st.bindings.end(),
                    [](const LoopBinding &b) { return b.annotation == LoopAnnotation::Parallel; });
                if (!has_par) {
                    st.bindings.push_back({outer_spatial, LoopAnnotation::Parallel, false});
                }
            }
            st.reorder_vars.push_back(c_var);
            changed = true;
            continue;
        }

        const auto it = std::find(st.reorder_vars.begin(), st.reorder_vars.end(), c_var);
        if (it != st.reorder_vars.end() && std::next(it) != st.reorder_vars.end()) {
            st.reorder_vars.erase(it);
            st.reorder_vars.push_back(c_var);
            changed = true;
        } else if (st.reorder_vars.empty()) {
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

// Attempts to narrow an existing X-tile split factor on `spec` down to `target_tx_elems`.
// Mutates `spec` in place; returns true if narrowed.
bool try_narrow_existing_x_tile(FuncScheduleSpec &spec,
                                const FuncNode &node,
                                int target_tx_elems) {
    if (spec.tile_x <= target_tx_elems) {
        return false;
    }
    const int old_tx = spec.tile_x;
    if (!update_split_factor_for_dim(spec, node, /*dim_index=*/0, old_tx, target_tx_elems)) {
        return false;
    }
    spec.tile_x = (std::max)(target_tx_elems, 2);
    if (!spec.stages.empty()) {
        const std::string &x_var = node.root_bounds[0].var;
        for (const auto &sp : spec.stages[0].splits) {
            if (!sp.is_rvar && sp.old_var == x_var) {
                spec.tile_x = sp.factor;
                break;
            }
        }
    }
    return true;
}

// Narrows `tile_x` or injects a safe outer X-strip split `(xo -> xo_tlb_o, xo_tlb_i)` on
// stage 0 so each strip spans at most `target_tx_elems`. Mutates `spec` in place.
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
    if (try_narrow_existing_x_tile(spec, node, target_tx_elems)) {
        return true;
    }
    if (spec.stages.empty()) {
        return false;
    }

    const std::string &x_var = node.root_bounds[0].var;
    StageScheduleSpec &s0 = spec.stages[0];
    std::string vec_outer_var;
    int vec_factor = 1;
    for (const auto &sp : s0.splits) {
        if (!sp.is_rvar && sp.old_var == x_var) {
            vec_outer_var = sp.outer_var;
            vec_factor = (std::max)(1, sp.factor);
            break;
        }
    }
    if (vec_outer_var.empty()) {
        return false;
    }

    const int outer_strip_factor = (std::max)(1, target_tx_elems / vec_factor);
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

    const auto rv_it = std::find(s0.reorder_vars.begin(), s0.reorder_vars.end(), vec_outer_var);
    if (rv_it != s0.reorder_vars.end()) {
        const size_t idx = static_cast<size_t>(std::distance(s0.reorder_vars.begin(), rv_it));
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

// Iteratively halves `spec.tile_y` while `*pages > tlb_budget`, recomputing `plan` and `*pages`
// after each reduction. Mutates `spec`, `plan`, and `*pages`; returns true if mutated.
bool try_halve_y_tile_for_tlb(int f_idx,
                              FuncScheduleSpec &spec,
                              const FuncNode &node,
                              ScheduleTree &candidate,
                              const FuncGraphInfo &dag,
                              const TraceReport &trace,
                              const Subgraph &sg,
                              const HardwareProfile &hw,
                              uint64_t page_size,
                              uint64_t tlb_budget,
                              SubgraphFootprintPlan &plan,
                              uint64_t *pages) {
    bool mutated = false;
    while (*pages > tlb_budget && spec.tile_y > 1) {
        const int old_ty = spec.tile_y;
        const int next_ty = (std::max)(1, old_ty / 2);
        if (!update_split_factor_for_dim(spec, node, /*dim_index=*/1, old_ty, next_ty)) {
            break;
        }
        if (!spec.stages.empty() && node.root_bounds.size() >= 2) {
            const std::string &y_var = node.root_bounds[1].var;
            bool synced = false;
            for (const auto &sp : spec.stages[0].splits) {
                if (!sp.is_rvar && sp.old_var == y_var) {
                    spec.tile_y = sp.factor;
                    synced = true;
                    break;
                }
            }
            if (!synced) {
                spec.tile_y = next_ty;
            }
        } else {
            spec.tile_y = next_ty;
        }
        if (spec.tile_y == old_ty) {
            break;
        }
        mutated = true;
        plan = compute_subgraph_footprints(candidate, dag, trace, sg, hw);
        const auto &updated_fp = plan.by_func.at(f_idx);
        *pages = compute_root_active_tlb_pages(
            f_idx, updated_fp.tile_x, updated_fp.tile_y, candidate, dag, sg, plan, page_size);
    }
    return mutated;
}

// Equation 3: Span-Aware TLB Page Thrashing Guard (with In-Place Strip/Channel Repair).
// Annotates `est_tlb_pages` on `sg` and attempts Y-halving, channel hoisting, and X-strip
// splitting on CPU `ComputeRoot` stages exceeding `tlb_utilization_cap * tlb_entries`.
bool evaluate_and_repair_tlb_pages(ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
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
    const uint64_t tlb_budget = (std::max)(uint64_t{1},
                                           static_cast<uint64_t>(std::floor(ptune.tlb_utilization_cap * static_cast<double>(tlb_entries))));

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
            spec->est_tlb_pages = (std::max)(uint64_t{1}, ceil_div(fp.alloc_bytes, page_size));
            continue;
        }

        uint64_t pages = compute_root_active_tlb_pages(
            f_idx, fp.tile_x, fp.tile_y, candidate, dag, sg, plan, page_size);
        spec->est_tlb_pages = pages;
        if (is_gpu || pages <= tlb_budget) {
            continue;
        }

        bool mutated = try_halve_y_tile_for_tlb(
            f_idx, *spec, node, candidate, dag, trace, sg, hw, page_size, tlb_budget, plan, &pages);

        if (pages > tlb_budget && try_hoist_planar_channel_loop(*spec, node)) {
            mutated = true;
            plan = compute_subgraph_footprints(candidate, dag, trace, sg, hw);
            const auto &updated_fp = plan.by_func.at(f_idx);
            pages = compute_root_active_tlb_pages(
                f_idx, updated_fp.tile_x, updated_fp.tile_y, candidate, dag, sg, plan, page_size);
        }

        if (pages > tlb_budget) {
            const int nat_lanes = (std::max)(1, hw.simd.natural_lanes(primary_type(node)));
            const uint64_t elem_b = (std::max)(uint64_t{1},
                                               bytes_per_point_u64(node) / static_cast<uint64_t>((std::max)(1, node.num_tuple_elements)));
            const int page_elems = (std::max)(nat_lanes, static_cast<int>(page_size / elem_b));
            // Progressively narrow X strip width (`page_elems`, `/2`, `/4`, min `2 * nat_lanes`)
            // when a single page-wide strip across deep multi-buffer pyramids still exceeds `tlb_budget`.
            for (int div : {1, 2, 4}) {
                if (pages <= tlb_budget) {
                    break;
                }
                const int target_tx = (std::max)(nat_lanes * 2, page_elems / div);
                if (try_inject_x_strip_split_for_tlb(*spec, node, candidate, target_tx)) {
                    mutated = true;
                    plan = compute_subgraph_footprints(candidate, dag, trace, sg, hw);
                    const auto &updated_fp = plan.by_func.at(f_idx);
                    pages = compute_root_active_tlb_pages(
                        f_idx, updated_fp.tile_x, updated_fp.tile_y, candidate, dag, sg, plan, page_size);
                }
            }
        }

        spec->est_tlb_pages = pages;
        if (pages > tlb_budget) {
            std::ostringstream oss;
            oss << "Rule 3 (TLB thrashing guard): Func '" << node.name
                << "' touches " << pages << " active pages > 0.80 * tlb_entries ("
                << tlb_budget << " pages)";
            *reject_reason = oss.str();
            if (aslog::aslog_level() >= 2) {
                std::map<int, std::pair<uint64_t, uint64_t>> dbg_leaves;
                uint64_t dbg_ext = 0;
                std::unordered_set<int> dbg_vis;
                const auto &dbg_fp = plan.by_func.at(f_idx);
                collect_active_read_leaves(f_idx, dbg_fp.tile_x, dbg_fp.tile_y, candidate, dag,
                                           &dbg_leaves, &dbg_ext, &dbg_vis);
                aslog(2) << "ProfileGuided [Pruner]: " << *reject_reason
                         << " (tx=" << dbg_fp.tile_x << ", ty=" << dbg_fp.tile_y
                         << ", leaves=" << dbg_leaves.size() << ")\n";
                for (const auto &[lp, lb] : dbg_leaves) {
                    const FuncScheduleSpec *lps = find_spec(candidate, dag.nodes[lp]);
                    const uint64_t alloc_b = plan.by_func.count(lp) ? plan.by_func.at(lp).alloc_bytes : 0ULL;
                    aslog(2) << "   leaf=" << dag.nodes[lp].name
                             << " box=" << lb.first << "x" << lb.second
                             << " place=" << (lps ? static_cast<int>(lps->placement) : -1)
                             << " alloc=" << alloc_b << "\n";
                }
            }
            return false;
        }
        if (mutated) {
            *repaired_tlb = true;
        }
    }

    return true;
}

// Sums load operations from `ComputeInline` producers transitively inlined into `node`
// (bounded to depth 8). Pure function.
int64_t sum_inlined_loads(const FuncNode &node,
                          const ScheduleTree &candidate,
                          const FuncGraphInfo &dag,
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

struct StageUnrollFactors {
    int spatial_unroll = 1;
    int channel_unroll = 1;
    int rvar_unroll = 1;
};

// Computes effective spatial, small-channel (`pg_ci*`), and RVar unroll products for stage `s`
// of `node`. Pure function.
StageUnrollFactors compute_stage_unroll_factors(const FuncNode &node,
                                                const FuncScheduleSpec &spec,
                                                size_t s) {
    StageUnrollFactors uf;
    uf.spatial_unroll = (s == 0) ? (std::max)(1, spec.unroll_factor) : 1;
    if (s >= spec.stages.size()) {
        return uf;
    }

    const auto var_extents = compute_stage_var_extents(node, spec, s);
    int binding_spatial_prod = 1;
    for (const auto &b : spec.stages[s].bindings) {
        if (b.annotation != LoopAnnotation::Unroll) {
            continue;
        }
        int ext = 1;
        const auto it = var_extents.find(b.var);
        if (it != var_extents.end()) {
            ext = static_cast<int>((std::min)(it->second, uint64_t{1024}));
        }
        if (b.is_rvar) {
            uf.rvar_unroll = (std::min)(1024, uf.rvar_unroll * (std::max)(1, ext));
        } else if (b.var.rfind("pg_ci", 0) == 0 && ext <= 4) {
            // Small channel unrolling (`0..3`) shares spatial/coordinate loads via CSE.
            uf.channel_unroll = (std::max)(uf.channel_unroll, ext);
        } else {
            binding_spatial_prod = (std::min)(1024, binding_spatial_prod * (std::max)(1, ext));
        }
    }
    uf.spatial_unroll = (std::max)(uf.spatial_unroll, binding_spatial_prod);
    return uf;
}

// Verifies stage `s` of `node` stays within vector/thread live-SSA register pressure and RDom
// unroll bounds. Writes `reject_reason` and returns false on violation.
bool check_stage_register_unroll_cap(const FuncGraphInfo &dag,
                                     const FuncNode &node,
                                     const FuncScheduleSpec &spec,
                                     size_t s,
                                     int tuple_elems,
                                     int64_t inlined_loads,
                                     int available_regs,
                                     const PrunerTuningConfig &ptune,
                                     std::string *reject_reason) {
    const bool is_assoc_fma_reduction =
        (s < node.stages.size() && !node.stages[s].rvars.empty() &&
         !node.stages[s].has_scatter_store && !node.stages[s].has_sequential_self_dep);
    const bool feeds_contraction_consumer = [&]() {
        if (s != 0 || (!node.is_output && node.consumers.size() != 1)) {
            return false;
        }
        if (!node.consumers.empty()) {
            const FuncNode *cn = dag.find_node(node.consumers[0]);
            if (cn != nullptr && cn->stages.empty()) {
                return false;
            }
        }
        for (const std::string &pname : node.producers) {
            const FuncNode *pn = dag.find_node(pname);
            if (pn && pn->stages.size() >= 2 && !pn->stages.back().rvars.empty()) {
                return true;
            }
        }
        return node.stages.size() >= 2 && !node.stages.back().rvars.empty();
    }();

    int base_live_ssa = (s < node.stages.size() && node.stages[s].live_ssa_values > 0) ?
                            node.stages[s].live_ssa_values :
                            (tuple_elems + 2);
    if (s == 0 && inlined_loads > 0) {
        base_live_ssa += static_cast<int>((std::min)(inlined_loads, int64_t{4}));
    }
    const int max_simultaneous = (std::max)(2, available_regs / 2);
    const int live_vectors_per_iter = std::clamp(base_live_ssa, 2, (std::min)(8, max_simultaneous));

    const StageUnrollFactors uf = compute_stage_unroll_factors(node, spec, s);
    const int reg_budget = (std::max)(2, static_cast<int>(std::floor(ptune.register_total_utilization_cap *
                                                                     static_cast<double>(available_regs))));
    int max_unroll = (std::max)(1, static_cast<int>(std::floor(ptune.register_unroll_utilization_cap *
                                                               static_cast<double>(available_regs) /
                                                               static_cast<double>(live_vectors_per_iter))));
    int total_live_regs =
        uf.spatial_unroll * live_vectors_per_iter + (uf.channel_unroll - 1) * tuple_elems;

    const bool is_gpu_register_tile =
        (spec.memory_type == MemoryType::Register && spec.placement == PlacementKind::ComputeAt);
    int eff_reg_budget = reg_budget;
    if (is_assoc_fma_reduction || feeds_contraction_consumer || is_gpu_register_tile) {
        // Register-promoted subtiles, associative FMA micro-kernels, and their 1-to-1 epilogues hold
        // 1 register per `(ux, uy, uc)` element plus 2 streaming operand temporaries (`12 + 2 <= 15` on AVX2).
        max_unroll = (std::max)(1, available_regs - 3);
        eff_reg_budget = (std::max)(reg_budget, available_regs - 1);
        total_live_regs = uf.spatial_unroll * uf.channel_unroll * tuple_elems + 2;
    }
    if ((uf.spatial_unroll > 1 || uf.channel_unroll > 1) &&
        (uf.spatial_unroll > max_unroll || total_live_regs > eff_reg_budget)) {
        std::ostringstream oss;
        oss << "Rule 4 (Register pressure unroll cap): Func '" << node.name
            << "' stage " << s << " spatial unroll " << uf.spatial_unroll
            << " (channel_unroll=" << uf.channel_unroll << ", live_regs=" << total_live_regs
            << ") > RegBudget (" << reg_budget << ", Regs=" << available_regs << ")";
        *reject_reason = oss.str();
        return false;
    }

    const int max_rvar_unroll = (std::max)(ptune.max_rvar_unroll, max_unroll * 4);
    if (uf.rvar_unroll > max_rvar_unroll) {
        std::ostringstream oss;
        oss << "Rule 4 (RDom unroll cap): Func '" << node.name
            << "' stage " << s << " RVar unroll " << uf.rvar_unroll
            << " > cap (" << max_rvar_unroll << ")";
        *reject_reason = oss.str();
        return false;
    }
    return true;
}

// Equation 4: Vector / Thread Register Pressure Unroll Cap.
bool evaluate_register_unroll_cap(const ScheduleTree &candidate,
                                  const FuncGraphInfo &dag,
                                  const Subgraph &sg,
                                  const HardwareProfile &hw,
                                  bool is_gpu,
                                  std::string *reject_reason,
                                  const PrunerTuningConfig &ptune = PrunerTuningConfig{}) {
    const int cpu_vec_regs = (std::max)(1, hw.simd.num_vector_registers);
    const int gpu_thread_regs = hw.gpu.max_registers_per_thread > 0 ?
                                    (std::min)(96, hw.gpu.max_registers_per_thread) :
                                    32;
    const int available_regs = is_gpu ? (std::max)(cpu_vec_regs, gpu_thread_regs) : cpu_vec_regs;

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        const FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement == PlacementKind::ComputeInline) {
            continue;
        }

        const int tuple_elems = (std::max)(1, node.num_tuple_elements);
        const int64_t inlined_loads = sum_inlined_loads(node, candidate, dag);
        const size_t num_stages = (std::max)(size_t{1}, node.stages.size());
        for (size_t s = 0; s < num_stages; ++s) {
            if (!check_stage_register_unroll_cap(
                    dag, node, *spec, s, tuple_elems, inlined_loads, available_regs, ptune, reject_reason)) {
                return false;
            }
        }
    }
    return true;
}

// Sums total baseline ALU operations across all stages and RDom domains of `node`. Pure function.
uint64_t total_func_base_alu_ops(const FuncNode &node) {
    if (node.stages.empty()) {
        return estimated_root_points_u64(node);
    }
    uint64_t total = 0;
    for (const auto &st : node.stages) {
        uint64_t pure_pts = 1ULL;
        if (!st.pure_dims.empty()) {
            for (const auto &d : st.pure_dims) {
                pure_pts = saturating_mul(
                    pure_pts, static_cast<uint64_t>((std::max)(int64_t{1}, d.extent_est)));
            }
        } else {
            pure_pts = estimated_root_points_u64(node);
        }
        uint64_t rdom_pts = 1ULL;
        for (const auto &r : st.rvars) {
            rdom_pts = saturating_mul(
                rdom_pts, static_cast<uint64_t>((std::max)(int64_t{1}, r.extent_est)));
        }
        const uint64_t stage_pts = saturating_mul(pure_pts, rdom_pts);
        const uint64_t alu_per_pt = static_cast<uint64_t>((std::max)(int64_t{1}, st.ops.total_alu_ops()));
        total = saturating_add(total, saturating_mul(stage_pts, alu_per_pt));
    }
    return (std::max)(uint64_t{1}, total);
}

bool stage_is_vectorized_or_threaded(const FuncScheduleSpec &spec, size_t stage_idx, bool is_gpu) {
    if (stage_idx >= spec.stages.size()) {
        return false;
    }
    for (const auto &b : spec.stages[stage_idx].bindings) {
        if (b.annotation == LoopAnnotation::Vectorize) {
            return true;
        }
        if (is_gpu && (b.annotation == LoopAnnotation::GPUThread ||
                       b.annotation == LoopAnnotation::GPULane)) {
            return true;
        }
    }
    return false;
}

// Computes the effective FLOP/ALU throughput scaling factor relative to 32-bit SIMD/warp peak,
// accounting for scalarization, optional scatter/stride penalties, and narrow-type SIMD packing.
double compute_stage0_simd_penalty(const FuncNode &node,
                                   const FuncScheduleSpec &exec_spec,
                                   const TraceReport &trace,
                                   const HardwareProfile &hw,
                                   bool is_gpu,
                                   bool include_scatter_and_stride,
                                   const PrunerTuningConfig &ptune) {
    const Type t = primary_type(node);
    const bool is_vec = stage_is_vectorized_or_threaded(exec_spec, 0, is_gpu);
    double vec_penalty = 1.0;
    if (!is_vec) {
        vec_penalty = is_gpu ?
                          static_cast<double>((std::max)(1, hw.gpu.warp_or_simdgroup_width)) :
                          static_cast<double>((std::max)(1, hw.simd.natural_lanes(t)));
    }

    if (include_scatter_and_stride) {
        for (const auto &st : node.stages) {
            if (st.has_scatter_store) {
                vec_penalty *= ptune.histogram_simd_penalty;
                break;
            }
        }
        if (trace.trace_succeeded) {
            const auto tit = trace.func_summaries.find(node.name);
            if (tit != trace.func_summaries.end() && tit->second.inner_load_stride_abs > 1) {
                vec_penalty *= ptune.strided_load_simd_penalty;
            }
        }
    }

    if (!is_gpu && is_vec) {
        if (t.is_int_or_uint() && t.bits() > 0 && t.bits() < 32) {
            // Narrow integer SIMD packs `32 / bits` lanes per register relative to FP32.
            vec_penalty *= static_cast<double>((std::max)(8, t.bits())) / 32.0;
        } else if (t.is_float() && t.bits() == 16 && hw.simd.fp16_native) {
            vec_penalty *= 0.5;
        }
    }
    return vec_penalty;
}

// Zeroes `est_roofline_ns` on `ComputeInline` Funcs in `sg` and attributes their recomputed
// FLOPs to their enclosing realized host in `*inlined_flops_into_host`; returns total inline FLOPs.
double accumulate_inlined_host_flops(ScheduleTree &candidate,
                                     const FuncGraphInfo &dag,
                                     const TraceReport &trace,
                                     const Subgraph &sg,
                                     const SubgraphFootprintPlan &plan,
                                     const HardwareProfile &hw,
                                     bool is_gpu,
                                     const PrunerTuningConfig &ptune,
                                     std::map<int, double> *inlined_flops_into_host) {
    double total_inline_flops = 0.0;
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
        const double vec_penalty = compute_stage0_simd_penalty(
            node, *exec_spec, trace, hw, is_gpu, /*include_scatter_and_stride=*/false, ptune);
        const double inline_flops = base_ops * fp.recompute_rho * vec_penalty;
        (*inlined_flops_into_host)[fp.root_host_idx] += inline_flops;
        total_inline_flops += inline_flops;
    }
    return total_inline_flops;
}

// Estimates external input buffer DRAM bytes read by a `ComputeRoot` stage `node` that has no
// internal Func producers, bounded to `16x` output bytes to guard unestimated huge inputs.
uint64_t estimate_external_input_root_bytes(const FuncNode &node, const FuncGraphInfo &dag) {
    uint64_t ext_root_bytes = 0;
    for (const auto &arg : dag.inferred_args) {
        if (!arg.is_input() || !arg.is_buffer()) {
            continue;
        }
        uint64_t pts = estimated_root_points_u64(node);
        if (!arg.argument_estimates.buffer_estimates.empty()) {
            pts = 1ULL;
            for (const auto &r : arg.argument_estimates.buffer_estimates) {
                if (const auto ce = as_const_int(r.extent)) {
                    pts = saturating_mul(pts, static_cast<uint64_t>((std::max)(int64_t{1}, *ce)));
                }
            }
        }
        ext_root_bytes = saturating_add(
            ext_root_bytes,
            saturating_mul(pts, static_cast<uint64_t>((std::max)(1, arg.type.bytes()))));
    }
    const uint64_t max_reasonable_in =
        saturating_mul((std::max)(uint64_t{64}, estimated_root_bytes_u64(node)), 16ULL);
    ext_root_bytes = (std::min)(ext_root_bytes, max_reasonable_in);
    return ext_root_bytes > 0 ? ext_root_bytes : estimated_root_bytes_u64(node);
}

// Estimates total DRAM read + write bytes for `ComputeRoot` Func `f_idx` across its own
// realization write and all upstream `ComputeRoot` or external buffer reads. Pure function.
double estimate_root_func_dram_bytes(int f_idx,
                                     const FuncNode &node,
                                     const PerFuncFootprint &fp,
                                     const ScheduleTree &candidate,
                                     const FuncGraphInfo &dag,
                                     const std::unordered_set<int> &sg_set,
                                     bool is_gpu) {
    double func_dram_bytes = static_cast<double>(estimated_root_bytes_u64(node));

    std::map<int, std::pair<uint64_t, uint64_t>> leaf_boxes;
    uint64_t ext_tile_bytes = 0;
    std::unordered_set<int> visited;
    collect_active_read_leaves(f_idx, fp.tile_x, fp.tile_y, candidate, dag,
                               &leaf_boxes, &ext_tile_bytes, &visited);

    bool any_root_leaf = false;
    for (const auto &[p_idx, box] : leaf_boxes) {
        (void)box;
        const FuncNode &pnode = dag.nodes[p_idx];
        const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
        const bool p_is_root =
            !sg_set.count(p_idx) || !pspec || pspec->placement == PlacementKind::ComputeRoot;
        if (!p_is_root) {
            continue;
        }
        any_root_leaf = true;
        const EdgeSpanInfo edge = summarize_edge(pnode, node);
        const uint64_t h_p = dim_extent_u64(pnode, 1);
        const double strip_halo_factor =
            (fp.tile_y < h_p && edge.span_y > 1) ?
                static_cast<double>(fp.tile_y + edge.span_y - 1) / static_cast<double>(fp.tile_y) :
                1.0;
        func_dram_bytes +=
            static_cast<double>(estimated_root_bytes_u64(pnode)) * (std::min)(2.0, strip_halo_factor);
    }

    if (!any_root_leaf && (ext_tile_bytes > 0 || (node.is_output && !dag.inferred_args.empty()))) {
        double ext_bytes = static_cast<double>(estimate_external_input_root_bytes(node, dag));
        // Law 1 (Memory Placement & Staging Law — Contraction Panel Reload Accounting):
        // On outer-product contractions (`has_rvar_bound_producer`), each threadblock / L2 tile
        // re-streams external operand panels across orthogonal output tiles; cooperative `.in()`
        // staging (`WrapEdge`) and 2D `(cx * cy)` register tiles divide off-chip reloads.
        int num_in_bufs = 0;
        for (const auto &arg : dag.inferred_args) {
            if (arg.is_input() && arg.is_buffer()) {
                ++num_in_bufs;
            }
        }
        bool has_rvar_operand = false;
        if (node.root_bounds.size() >= 2 && num_in_bufs >= 2) {
            for (int s_idx : sg_set) {
                for (const StageAnalysis &sa : dag.nodes[s_idx].stages) {
                    if (sa.has_rvar_bound_producer && sa.rvar_mux_branch_factor <= 1 &&
                        !sa.has_scatter_store && !sa.has_sequential_self_dep) {
                        has_rvar_operand = true;
                        break;
                    }
                }
            }
        }
        if (has_rvar_operand) {
            int staged_in_count = 0;
            int async_in_count = 0;
            int max_reg_tile = 1;
            for (int s_idx : sg_set) {
                if (const FuncScheduleSpec *ss = find_spec(candidate, dag.nodes[s_idx])) {
                    max_reg_tile = (std::max)(max_reg_tile, ss->unroll_factor);
                    for (const VirtualStageSpec &vn : ss->virtual_nodes) {
                        if (vn.kind == VirtualNodeKind::WrapEdge) {
                            ++staged_in_count;
                            if (vn.memory_type == MemoryType::GPUSharedAsync) {
                                ++async_in_count;
                            }
                        }
                    }
                }
            }
            const FuncScheduleSpec *root_spec = find_spec(candidate, node);
            const uint64_t trips = root_spec ?
                                       estimate_parallel_trips(node, *root_spec, fp.tile_x, fp.tile_y, is_gpu) :
                                       uint64_t{16};
            const double ortho_blocks = std::clamp(std::sqrt(static_cast<double>((std::max)(uint64_t{1}, trips))), 1.0, 64.0);
            double reload_mult = 1.0;
            if (staged_in_count > 0) {
                const double overlap_discount = (async_in_count > 0) ? 0.90 : 1.0;
                const double dual_stage_div = (staged_in_count >= 2) ? 1.0 : 1.35;
                reload_mult = ortho_blocks * overlap_discount * dual_stage_div /
                              std::sqrt(static_cast<double>((std::max)(1, max_reg_tile)));
            } else {
                reload_mult = ortho_blocks * 4.0 /
                              std::sqrt(static_cast<double>((std::max)(1, max_reg_tile)));
            }
            ext_bytes *= (std::max)(1.0, reload_mult);
        }
        func_dram_bytes += ext_bytes;
    }
    return func_dram_bytes;
}

// Estimates parallel wave tail-imbalance and thread-pool barrier / GPU kernel launch overhead
// (in ns) for `ComputeRoot` stage `node`. Pure function.
double estimate_root_imbalance_and_launch_ns(const FuncNode &node,
                                             const FuncScheduleSpec &spec,
                                             const PerFuncFootprint &fp,
                                             double ideal_func_ns,
                                             uint64_t target_parallel_units,
                                             bool is_gpu,
                                             const HardwareProfile &hw,
                                             const PrunerTuningConfig &ptune) {
    const uint64_t trips = estimate_parallel_trips(node, spec, fp.tile_x, fp.tile_y, is_gpu);
    const bool tiny_serial_table =
        (!is_gpu && trips <= 1 &&
         estimated_root_points_u64(node) < ptune.tiny_serial_table_max_points);

    double wave_imbalance_ns = 0.0;
    if (!tiny_serial_table) {
        const uint64_t waves = ceil_div(trips, target_parallel_units);
        const double utilization =
            static_cast<double>(trips) /
            static_cast<double>((std::max)(uint64_t{1}, saturating_mul(waves, target_parallel_units)));
        wave_imbalance_ns = ideal_func_ns * ((1.0 / (std::max)(1e-4, utilization)) - 1.0);
    }

    const double launch_overhead_ns =
        is_gpu ? (hw.memory_system.gpu_launch_ns > 0.0 ? hw.memory_system.gpu_launch_ns : ptune.gpu_kernel_launch_ns) :
                 (trips > 1 ? (ptune.cpu_parallel_barrier_ns +
                               ptune.cpu_per_task_dispatch_ns *
                                   (std::min)(static_cast<double>(trips), 512.0)) :
                              0.0);
    const double alloc_overhead_ns =
        !node.is_output ?
            (static_cast<double>((std::max)(int64_t{0}, node.estimated_root_bytes)) *
             hw.memory_system.alloc_ns_per_byte) :
            0.0;
    return wave_imbalance_ns + launch_overhead_ns + alloc_overhead_ns;
}

// Equation 5: Recompute- & Fanout-Aware Roofline Lower-Bound Latency Scorer.
// Annotates `est_roofline_ns` on each Func in `sg` and writes total subgraph Roofline
// lower-bound latency (`max(FLOPs / PeakFLOPs, DRAM / BW_DRAM) + T_imbalance`) to `*roofline_ns_out`.
void evaluate_roofline_lower_bound(ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
                                   const TraceReport &trace,
                                   const Subgraph &sg,
                                   const SubgraphFootprintPlan &plan,
                                   const HardwareProfile &hw,
                                   bool is_gpu,
                                   double *roofline_ns_out,
                                   const PrunerTuningConfig &ptune = PrunerTuningConfig{}) {
    const double peak_flops_per_ns = (std::max)(1e-3, hw.memory_system.peak_fp32_gflops);
    const double dram_bytes_per_ns = (std::max)(1e-3, hw.memory_system.sustained_dram_bw_gbps);
    const std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    const uint64_t target_parallel_units =
        is_gpu ? static_cast<uint64_t>((std::max)(1, hw.gpu.compute_units)) :
                 static_cast<uint64_t>((std::max)(1, hw.core_topology.effective_threads()));

    std::map<int, double> inlined_flops_into_host;
    double total_effective_flops = accumulate_inlined_host_flops(
        candidate, dag, trace, sg, plan, hw, is_gpu, ptune, &inlined_flops_into_host);
    double total_dram_bytes = 0.0;
    double total_imbalance_and_launch_ns = 0.0;

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement == PlacementKind::ComputeInline) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);

        const double base_ops = static_cast<double>(total_func_base_alu_ops(node));
        const double vec_penalty = compute_stage0_simd_penalty(
            node, *spec, trace, hw, is_gpu, /*include_scatter_and_stride=*/true, ptune);
        const double own_flops = base_ops * fp.recompute_rho * vec_penalty;
        const double func_flops = own_flops + inlined_flops_into_host[f_idx];

        const double func_dram_bytes =
            (spec->placement == PlacementKind::ComputeRoot) ?
                estimate_root_func_dram_bytes(f_idx, node, fp, candidate, dag, sg_set, is_gpu) :
                0.0;
        const double ideal_func_ns =
            (std::max)(func_flops / peak_flops_per_ns, func_dram_bytes / dram_bytes_per_ns);
        const double func_imbalance_ns =
            (spec->placement == PlacementKind::ComputeRoot) ?
                estimate_root_imbalance_and_launch_ns(
                    node, *spec, fp, ideal_func_ns, target_parallel_units, is_gpu, hw, ptune) :
                0.0;

        spec->est_roofline_ns = ideal_func_ns + func_imbalance_ns;
        total_effective_flops += own_flops;
        total_dram_bytes += func_dram_bytes;
        total_imbalance_and_launch_ns += func_imbalance_ns;
    }

    *roofline_ns_out =
        (std::max)(total_effective_flops / peak_flops_per_ns, total_dram_bytes / dram_bytes_per_ns) +
        total_imbalance_and_launch_ns;
}

struct DiversitySignature {
    std::string coarse_archetype;
    std::string fine_signature;
};

struct SubgraphPlacementSummary {
    int num_inline = 0;
    int num_sliding_window = 0;
    int num_tile_2d = 0;
    int num_strip_1d = 0;
    int num_internal_root = 0;
    int num_gpu_shared = 0;
    int num_shared_in = 0;
    int num_async_in = 0;
    int max_reg_unroll = 1;
    bool has_rfactor = false;
    bool has_atomic = false;
    bool has_compute_with = false;
    bool has_tensor_tile = false;
    bool has_gpu_lanes = false;
    bool has_self_wrap = false;
    bool has_sme_streaming = false;
    bool sink_has_2d_tile = false;
    bool sink_has_unroll = false;
    bool sink_has_inner_perm = false;
};

// Maps subgraph placement counts into a coarse strategy archetype name before RDom/fusion suffixes.
std::string classify_base_coarse_archetype(const SubgraphPlacementSummary &s, bool is_gpu) {
    if (is_gpu) {
        if (s.num_gpu_shared > 0) {
            return "gpu_shared_fused";
        }
        if (s.num_internal_root > 0) {
            return "gpu_multi_kernel";
        }
        if (s.num_tile_2d + s.num_strip_1d + s.num_sliding_window > 0) {
            return "gpu_local_fused";
        }
        if (s.num_inline > 0) {
            return "gpu_inline_fused";
        }
        return s.sink_has_unroll ? "gpu_single_unrolled" : "gpu_single_base";
    }

    if (s.num_sliding_window > 0) {
        return "cpu_sliding_window";
    }
    if (s.num_tile_2d > 0) {
        return "cpu_tile_fused_2d";
    }
    if (s.num_strip_1d > 0) {
        return "cpu_strip_fused_1d";
    }
    if (s.num_internal_root > 0) {
        return "cpu_conservative_root";
    }
    if (s.num_inline > 0) {
        return "cpu_all_inline";
    }
    if (s.sink_has_2d_tile) {
        return s.sink_has_unroll ? "cpu_single_2d_unrolled" : "cpu_single_2d";
    }
    return "cpu_single_1d";
}

// Computes coarse strategy archetype and fine per-Func placement signature for diversity-aware
// candidate selection. Pure function.
DiversitySignature compute_diversity_signature(const ScheduleTree &candidate,
                                               const FuncGraphInfo &dag,
                                               const Subgraph &sg,
                                               bool is_gpu) {
    const std::unordered_set<int> cut_sinks(sg.root_cut_func_indices.begin(),
                                            sg.root_cut_func_indices.end());
    SubgraphPlacementSummary summary;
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

        int wrap_mem = -1;
        for (const VirtualStageSpec &vn : spec->virtual_nodes) {
            if (vn.kind == VirtualNodeKind::WrapEdge) {
                wrap_mem = static_cast<int>(vn.memory_type);
                ++summary.num_shared_in;
                if (vn.memory_type == MemoryType::GPUSharedAsync) {
                    ++summary.num_async_in;
                }
                if (!vn.compute_with_peer_func.empty()) {
                    summary.has_compute_with = true;
                }
            } else if (vn.kind == VirtualNodeKind::SelfWrapRoot) {
                summary.has_self_wrap = true;
            }
        }
        fine << static_cast<int>(spec->placement) << ':'
             << static_cast<int>(spec->memory_type) << ':'
             << (spec->fold_storage.has_value() ? 1 : 0) << ':'
             << spec->unroll_factor << ':'
             << (summary.has_self_wrap ? 1 : 0) << ':'
             << wrap_mem << ';';

        summary.max_reg_unroll = (std::max)(summary.max_reg_unroll, spec->unroll_factor);
        if (!spec->compute_with_func.empty()) {
            summary.has_compute_with = true;
        }
        if (!spec->tile_extents.empty()) {
            summary.has_tensor_tile = true;
        }
        for (const auto &st : spec->stages) {
            if (st.rfactor.enabled) {
                summary.has_rfactor = true;
            }
            if (st.use_atomic) {
                summary.has_atomic = true;
            }
            if (!st.sme_streaming_var.empty()) {
                summary.has_sme_streaming = true;
            }
            for (const auto &lb : st.bindings) {
                if (lb.annotation == LoopAnnotation::GPULane) {
                    summary.has_gpu_lanes = true;
                }
            }
        }
        if (spec->memory_type == MemoryType::GPUShared) {
            ++summary.num_gpu_shared;
        }

        if (is_sink) {
            const auto [tx, ty] = infer_tile_xy(node, *spec);
            (void)tx;
            if (ty > 1) {
                summary.sink_has_2d_tile = true;
            }
            if (spec->unroll_factor > 1) {
                summary.sink_has_unroll = true;
            }
            if (node.root_bounds.size() >= 3 &&
                !is_channel_hoisted_outside_spatial_tile(node, *spec, node.root_bounds[2].var)) {
                summary.sink_has_inner_perm = true;
            }
            continue;
        }

        switch (spec->placement) {
        case PlacementKind::ComputeInline:
            ++summary.num_inline;
            break;
        case PlacementKind::StoreAtComputeAt:
            ++summary.num_sliding_window;
            break;
        case PlacementKind::ComputeAt: {
            const auto [tx, ty] = infer_tile_xy(node, *spec);
            (void)tx;
            if (ty > 1 || spec->memory_type == MemoryType::GPUShared) {
                ++summary.num_tile_2d;
            } else {
                ++summary.num_strip_1d;
            }
            break;
        }
        case PlacementKind::ComputeRoot:
            ++summary.num_internal_root;
            break;
        }
    }

    std::string coarse = classify_base_coarse_archetype(summary, is_gpu);
    const bool is_all_root = (coarse == "cpu_conservative_root" || coarse == "gpu_multi_kernel");
    if (summary.has_rfactor) {
        coarse += "+rfactor";
    } else if (summary.has_atomic) {
        coarse += "+atomic";
    }
    if (!is_all_root) {
        if (summary.num_async_in > 0) {
            coarse += "+cp_async";
        } else if (summary.num_shared_in > 0) {
            coarse += "+sh_in";
        }
        if (summary.max_reg_unroll >= 4) {
            coarse += "+reg2d";
        }
        if (summary.has_tensor_tile) {
            coarse += summary.has_gpu_lanes ? "+tensor1w" : "+tensor";
        } else if (summary.has_gpu_lanes) {
            coarse += "+lanes";
        }
        if (summary.has_compute_with) {
            coarse += "+cwith";
        }
        if (summary.sink_has_inner_perm) {
            coarse += "+perm_in";
        }
    }

    if (summary.has_self_wrap) {
        coarse += "+selfwrap";
    }
    if (summary.has_sme_streaming) {
        coarse += "+sme2";
    }

    fine << "|rf=" << (summary.has_rfactor ? 1 : 0)
         << "|at=" << (summary.has_atomic ? 1 : 0)
         << "|sw=" << (summary.has_self_wrap ? 1 : 0)
         << "|sme2=" << (summary.has_sme_streaming ? 1 : 0)
         << "|cw=" << (summary.has_compute_with ? 1 : 0)
         << "|2d=" << (summary.sink_has_2d_tile ? 1 : 0);

    return {coarse, fine.str()};
}

// Checks that all subgraph Func indices are valid, present in `candidate`, and do not inline
// output, extern, or multi-stage update Funcs. Writes `reject_reason` on failure.
bool validate_subgraph_specs(const ScheduleTree &candidate,
                             const FuncGraphInfo &dag,
                             const Subgraph &sg,
                             std::string *reject_reason) {
    for (int f_idx : sg.func_indices) {
        if (f_idx < 0 || static_cast<size_t>(f_idx) >= dag.nodes.size()) {
            *reject_reason = "Invalid Func index in subgraph";
            return false;
        }
        const FuncNode &node = dag.nodes[f_idx];
        const FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            *reject_reason = "Missing FuncScheduleSpec for '" + node.name + "'";
            return false;
        }
        if (spec->placement == PlacementKind::ComputeInline &&
            (node.is_output || node.is_extern || node.stages.size() > 1)) {
            *reject_reason =
                "Illegal ComputeInline on output, extern, or update Func '" + node.name + "'";
            return false;
        }
    }
    return true;
}

struct EvaluatedCandidate {
    ScheduleTree tree;
    uint64_t hash = 0;
    double roofline_ns = 0.0;
    DiversitySignature sig;
};

// Deduplicates input schedules by `structural_hash()`, preserving first-seen order.
std::vector<ScheduleTree> deduplicate_candidates_by_hash(std::vector<ScheduleTree> candidates) {
    std::vector<ScheduleTree> unique_inputs;
    unique_inputs.reserve(candidates.size());
    std::unordered_set<uint64_t> seen_hashes;
    for (auto &cand : candidates) {
        if (seen_hashes.insert(cand.structural_hash()).second) {
            unique_inputs.push_back(std::move(cand));
        }
    }
    return unique_inputs;
}

// Retains soft-bounded candidates (excluding hard GPU/memory-limit/legality violations) plus a
// baseline schedule when strict cache bounds prune every candidate in `subgraph_id`.
std::vector<ScheduleTree> build_soft_bounded_fallback_candidates(
    std::vector<ScheduleTree> &unique_inputs,
    const ScheduleTree *least_violating_rejected,
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    int subgraph_id,
    const Target &target,
    const HardwareProfile &hw,
    int k,
    uint64_t memory_limit_bytes,
    const TuningConfig &tuning) {
    aslog(1) << "ProfileGuided: strict cache bounds pruned all " << unique_inputs.size()
             << " candidates in subgraph " << subgraph_id
             << "; retaining top soft-bounded candidates + baseline.\n";

    std::vector<std::pair<double, ScheduleTree>> soft_pool;
    for (auto &cand : unique_inputs) {
        const PruneDecision dec = evaluate_and_prune_subgraph(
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
    const int keep_soft = (std::min)((std::max)(1, k - 1), static_cast<int>(soft_pool.size()));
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

// Selects up to `k` indices from Roofline-sorted `feasible` across 3 passes (coarse archetype
// representatives, fine placement signatures up to `k / 2`, then pure Roofline rank), ordering
// fused archetypes ahead of multi-kernel `AllRoot` in Pass 1 so fast-compiling fused schedules
// run first under tight profiling budgets.
std::vector<size_t> select_diverse_top_k_indices(const std::vector<EvaluatedCandidate> &feasible,
                                                 int k) {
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

    const int fine_diversity_cap = (std::max)(static_cast<int>(selected_indices.size()), k / 2);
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

    const size_t num_pass1 = seen_coarse.size();
    if (selected_indices.size() > num_pass1) {
        std::sort(selected_indices.begin() + static_cast<std::ptrdiff_t>(num_pass1),
                  selected_indices.end());
    }
    std::stable_sort(
        selected_indices.begin(),
        selected_indices.begin() + static_cast<std::ptrdiff_t>((std::min)(num_pass1, selected_indices.size())),
        [&](size_t a, size_t b) {
            const bool a_root = feasible[a].sig.coarse_archetype == "cpu_conservative_root" ||
                                feasible[a].sig.coarse_archetype == "gpu_multi_kernel";
            const bool b_root = feasible[b].sig.coarse_archetype == "cpu_conservative_root" ||
                                feasible[b].sig.coarse_archetype == "gpu_multi_kernel";
            if (a_root != b_root) {
                return !a_root;
            }
            return feasible[a].roofline_ns < feasible[b].roofline_ns;
        });

    return selected_indices;
}

}  // namespace

PruneDecision evaluate_and_prune_subgraph(ScheduleTree &candidate,
                                          const FuncGraphInfo &dag,
                                          const TraceReport &trace,
                                          int subgraph_id,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          uint64_t memory_limit_bytes,
                                          const TuningConfig &tuning) {
    PruneDecision decision;
    Subgraph fallback_sg;
    const Subgraph *sg = resolve_subgraph(dag, subgraph_id, &fallback_sg);
    if (!sg || sg->func_indices.empty()) {
        return decision;
    }

    if (!validate_subgraph_specs(candidate, dag, *sg, &decision.reject_reason)) {
        decision.feasible = false;
        return decision;
    }

    const bool is_gpu = candidate_uses_gpu(candidate, *sg, dag, target);
    SubgraphFootprintPlan plan = compute_subgraph_footprints(candidate, dag, trace, *sg, hw);
    const PrunerTuningConfig &ptune = tuning.pruner;
    const uint64_t page_sz = static_cast<uint64_t>(
        hw.cache_hierarchy.page_size_bytes > 0 ? hw.cache_hierarchy.page_size_bytes : 4096);

    // Pre-populate L1, L2, TLB, and Roofline annotations so rejected candidates still carry
    // complete diagnostic metrics for soft-bound fallback ranking.
    std::string r1_reason;
    std::string r2_reason;
    const bool r1_ok = evaluate_l1_and_gpu_shared(
        candidate, dag, *sg, plan, hw, is_gpu, &r1_reason, ptune);
    const bool r2_ok = evaluate_l2_and_memory_limit(
        candidate, dag, *sg, plan, hw, is_gpu, memory_limit_bytes, &r2_reason, ptune);
    annotate_subgraph_tlb_pages(candidate, dag, *sg, plan, page_sz);
    evaluate_roofline_lower_bound(
        candidate, dag, trace, *sg, plan, hw, is_gpu, &decision.roofline_lower_bound_ns, ptune);

    if (!r1_ok) {
        decision.feasible = false;
        decision.reject_reason = std::move(r1_reason);
        return decision;
    }
    if (!r2_ok) {
        decision.feasible = false;
        decision.reject_reason = std::move(r2_reason);
        return decision;
    }

    if (!evaluate_and_repair_tlb_pages(candidate, dag, *sg, plan, trace, hw, is_gpu,
                                       &decision.repaired_tlb, &decision.reject_reason, ptune)) {
        decision.feasible = false;
        return decision;
    }

    if (decision.repaired_tlb) {
        if (!evaluate_l1_and_gpu_shared(candidate, dag, *sg, plan, hw, is_gpu,
                                        &decision.reject_reason, ptune) ||
            !evaluate_l2_and_memory_limit(candidate, dag, *sg, plan, hw, is_gpu,
                                          memory_limit_bytes, &decision.reject_reason, ptune)) {
            decision.feasible = false;
            return decision;
        }
    }

    if (!evaluate_register_unroll_cap(candidate, dag, *sg, hw, is_gpu,
                                      &decision.reject_reason, ptune)) {
        decision.feasible = false;
        return decision;
    }

    if (decision.repaired_tlb) {
        evaluate_roofline_lower_bound(
            candidate, dag, trace, *sg, plan, hw, is_gpu, &decision.roofline_lower_bound_ns, ptune);
    }

    decision.feasible = true;
    return decision;
}

std::vector<ScheduleTree> filter_and_rank_candidates(std::vector<ScheduleTree> candidates,
                                                     const FuncGraphInfo &dag,
                                                     const TraceReport &trace,
                                                     int subgraph_id,
                                                     const Target &target,
                                                     const HardwareProfile &hw,
                                                     int keep_top_k,
                                                     uint64_t memory_limit_bytes,
                                                     const TuningConfig &tuning,
                                                     SubgraphPruneStats *stats_out) {
    const int k = (std::max)(1, keep_top_k);
    Subgraph fallback_sg;
    const Subgraph *sg = resolve_subgraph(dag, subgraph_id, &fallback_sg);

    std::vector<ScheduleTree> unique_inputs = deduplicate_candidates_by_hash(std::move(candidates));
    if (stats_out != nullptr) {
        *stats_out = SubgraphPruneStats{};
        stats_out->unique_count = static_cast<int>(unique_inputs.size());
    }

    std::vector<EvaluatedCandidate> feasible;
    feasible.reserve(unique_inputs.size());
    std::map<uint64_t, size_t> feasible_by_hash;

    const ScheduleTree *least_violating_rejected = nullptr;
    double best_rejected_roofline_ns = std::numeric_limits<double>::infinity();
    std::map<std::string, int> reject_hist;

    for (auto &cand : unique_inputs) {
        const PruneDecision dec = evaluate_and_prune_subgraph(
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

        const uint64_t post_hash = cand.structural_hash();
        const bool is_gpu = sg ? candidate_uses_gpu(cand, *sg, dag, target) : target_uses_gpu(target);
        DiversitySignature sig = sg ?
                                     compute_diversity_signature(cand, dag, *sg, is_gpu) :
                                     DiversitySignature{"default", "default"};

        const auto existing_it = feasible_by_hash.find(post_hash);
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

    for (const auto &[rtag, cnt] : reject_hist) {
        aslog(2) << "ProfileGuided [Phase 2]: subgraph " << subgraph_id
                 << " rejected " << cnt << " by " << rtag << "\n";
    }
    if (stats_out != nullptr) {
        stats_out->feasible_count = static_cast<int>(feasible.size());
        stats_out->reject_histogram = reject_hist;
    }

    if (feasible.empty()) {
        if (stats_out != nullptr) {
            stats_out->soft_fallback_used = true;
        }
        return build_soft_bounded_fallback_candidates(
            unique_inputs, least_violating_rejected, dag, trace, subgraph_id,
            target, hw, k, memory_limit_bytes, tuning);
    }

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
            if (stats_out != nullptr) {
                stats_out->selected_archetypes.push_back(ec.sig.coarse_archetype);
            }
            all_kept.push_back(std::move(ec.tree));
        }
        return all_kept;
    }

    const std::vector<size_t> selected_indices = select_diverse_top_k_indices(feasible, k);
    std::vector<ScheduleTree> result;
    result.reserve(selected_indices.size());
    for (size_t pos = 0; pos < selected_indices.size(); ++pos) {
        const size_t idx = selected_indices[pos];
        aslog(2) << "ProfileGuided [Phase 2]: subgraph " << subgraph_id << " cand #" << pos
                 << " archetype=" << feasible[idx].sig.coarse_archetype
                 << " roofline_ms=" << (feasible[idx].roofline_ns * 1e-6) << "\n";
        if (stats_out != nullptr) {
            stats_out->selected_archetypes.push_back(feasible[idx].sig.coarse_archetype);
        }
        result.push_back(std::move(feasible[idx].tree));
    }
    return result;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
