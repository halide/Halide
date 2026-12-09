// Pruner TLB thrashing guard (Equation 3): active-page estimates per root tile and in-place
// Y-halving, channel-hoisting, and X-strip repairs.

#include "ASLog.h"
#include "Pruner.h"
#include "PrunerInternal.h"
#include "SaturatingMath.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

// Fallback for a profile that leaves `tlb_entries` unset (<= 0).
constexpr int kDefaultTlbEntries = 1024;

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

    const uint64_t contiguous_bound = ceil_div_u64(saturating_mul_u64(stride_bytes, rows), page_sz);
    const uint64_t strided_bound = saturating_mul_u64(rows, saturating_add_u64(ceil_div_u64(span_bytes, page_sz), 1ULL));
    const uint64_t pages_per_plane = (std::min)(contiguous_bound, strided_bound);
    return saturating_mul_u64((std::max)(uint64_t{1}, ps.active_planes), pages_per_plane);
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
            planar_channels = saturating_mul_u64(planar_channels, dim_extent_u64(buf_node, d));
        }
    }

    const uint64_t pixel_stride_bytes =
        interleaved ? saturating_mul_u64(bpp_per_tuple, interleaved_channels) : bpp_per_tuple;
    ps.row_stride_bytes = saturating_mul_u64(w, pixel_stride_bytes);
    ps.tile_span_bytes = saturating_mul_u64((std::min)(w, (std::max)(uint64_t{1}, active_tx)),
                                            pixel_stride_bytes);
    ps.active_rows = (std::min)(h, (std::max)(uint64_t{1}, active_ty));
    ps.active_planes = saturating_mul_u64(num_tuple, planar_channels);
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
                    arg_planes = saturating_mul_u64(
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
        arg_ps.row_stride_bytes = saturating_mul_u64(arg_w, elem_b);
        arg_ps.tile_span_bytes = saturating_mul_u64((std::min)(arg_w, eval_tx), elem_b);
        arg_ps.active_rows = (std::min)(arg_h, eval_ty);
        arg_ps.active_planes = arg_planes;
        ext_pages = saturating_add_u64(ext_pages, compute_plane_pages(arg_ps, page_size_bytes));
    }

    if (!added_inferred && ext_tile_bytes > 0) {
        ext_pages = saturating_add_u64(ext_pages, compute_plane_pages(out_ps, page_size_bytes));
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
            active_pages = saturating_add_u64(active_pages, ceil_div_u64(pfp.alloc_bytes, page_size_bytes));
        } else {
            const PlanePageSpec in_ps = build_buffer_plane_spec(
                pnode, pspec, box.first, box.second, /*packed_stride_elems=*/0,
                rnode, *rspec, host_has_reduction);
            active_pages = saturating_add_u64(active_pages, compute_plane_pages(in_ps, page_size_bytes));
        }
    }

    if (leaf_boxes.empty()) {
        active_pages = saturating_add_u64(
            active_pages,
            compute_external_input_tlb_pages(
                rnode, *rspec, dag, eval_tx, eval_ty, host_has_reduction,
                ext_tile_bytes, out_ps, page_size_bytes));
    }

    return active_pages;
}

// Sets and returns `est_tlb_pages` for Func `f_idx` (scheduled by `spec`) from `plan`: zero when
// inlined, the active pages of one `ComputeRoot` tile, or the pages of a nested Func's allocation.
uint64_t annotate_func_tlb_pages(FuncScheduleSpec &spec,
                                 int f_idx,
                                 const ScheduleTree &candidate,
                                 const FuncGraphInfo &dag,
                                 const Subgraph &sg,
                                 const SubgraphFootprintPlan &plan,
                                 uint64_t page_size_bytes) {
    const PerFuncFootprint &fp = plan.by_func.at(f_idx);
    if (spec.placement == PlacementKind::ComputeInline) {
        spec.est_tlb_pages = 0;
    } else if (spec.placement == PlacementKind::ComputeRoot) {
        spec.est_tlb_pages = compute_root_active_tlb_pages(
            f_idx, fp.tile_x, fp.tile_y, candidate, dag, sg, plan, page_size_bytes);
    } else {
        spec.est_tlb_pages = (std::max)(uint64_t{1}, ceil_div_u64(fp.alloc_bytes, page_size_bytes));
    }
    return spec.est_tlb_pages;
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

}  // namespace

void annotate_subgraph_tlb_pages(ScheduleTree &candidate,
                                 const FuncGraphInfo &dag,
                                 const Subgraph &sg,
                                 const SubgraphFootprintPlan &plan,
                                 uint64_t page_size_bytes) {
    for (int f_idx : sg.func_indices) {
        if (FuncScheduleSpec *spec = find_spec(candidate, dag.nodes[f_idx])) {
            annotate_func_tlb_pages(*spec, f_idx, candidate, dag, sg, plan, page_size_bytes);
        }
    }
}

bool evaluate_and_repair_tlb_pages(ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
                                   const Subgraph &sg,
                                   SubgraphFootprintPlan &plan,
                                   const TraceReport &trace,
                                   const HardwareProfile &hw,
                                   bool is_gpu,
                                   bool *repaired_tlb,
                                   Rejection *rejection,
                                   const PrunerTuningConfig &ptune) {
    const uint64_t page_size = static_cast<uint64_t>(
        hw.cache_hierarchy.page_size_bytes > 0 ? hw.cache_hierarchy.page_size_bytes : kDefaultPageSizeBytes);
    const uint64_t tlb_entries = static_cast<uint64_t>(
        hw.cache_hierarchy.tlb_entries > 0 ? hw.cache_hierarchy.tlb_entries : kDefaultTlbEntries);
    const uint64_t tlb_budget = (std::max)(uint64_t{1},
                                           static_cast<uint64_t>(std::floor(ptune.tlb_utilization_cap * static_cast<double>(tlb_entries))));

    // `est_tlb_pages` already matches `plan` (see `annotate_subgraph_tlb_pages`) until a repair
    // below changes the plan, after which each later Func is re-annotated.
    bool plan_changed = false;
    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }
        uint64_t pages = plan_changed ?
                             annotate_func_tlb_pages(*spec, f_idx, candidate, dag, sg, plan, page_size) :
                             spec->est_tlb_pages;
        if (spec->placement != PlacementKind::ComputeRoot || is_gpu || pages <= tlb_budget) {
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
        plan_changed = plan_changed || mutated;
        if (pages > tlb_budget) {
            std::ostringstream oss;
            oss << "Rule 3 (TLB thrashing guard): Func '" << node.name
                << "' touches " << pages << " active pages > " << std::fixed << std::setprecision(2)
                << ptune.tlb_utilization_cap << " * tlb_entries (" << tlb_budget << " pages)";
            *rejection = {RejectKind::TlbThrashing, oss.str()};
            if (aslog::aslog_level() >= 2) {
                std::map<int, std::pair<uint64_t, uint64_t>> dbg_leaves;
                uint64_t dbg_ext = 0;
                std::unordered_set<int> dbg_vis;
                const auto &dbg_fp = plan.by_func.at(f_idx);
                collect_active_read_leaves(f_idx, dbg_fp.tile_x, dbg_fp.tile_y, candidate, dag,
                                           &dbg_leaves, &dbg_ext, &dbg_vis);
                aslog(2) << "ProfileGuided [Pruner]: " << rejection->reason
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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
