#include "synthesis/Storage.h"

#include "analysis/Dataflow.h"
#include "schedule/Guards.h"
#include "synthesis/Tiling.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Privatizes one outer-dim slice of a scatter/histogram root (`hist_rows`, `histogram`) per
// `SelfWrapRoot` wrapper iteration in L1 `Stack` (CPU) or `GPUShared` (GPU), stripping the
// outer parallel / block loops `SelfWrapRoot` now provides.
void self_wrap_scatter_slices(const PlacementContext &ctx, const FuncNode &node, FuncScheduleSpec &spec, uint64_t cap_b) {
    const bool is_gpu = ctx.caps.is_gpu;
    const int64_t outer_slices = (std::max)(int64_t{1}, node.root_bounds.back().extent_est);
    const uint64_t slice_bytes = static_cast<uint64_t>(
        (node.estimated_root_bytes + outer_slices - 1) / outer_slices);
    if (slice_bytes == 0 || slice_bytes > cap_b || outer_slices < 8) {
        return;
    }
    StagingSpec vn;
    vn.kind = StagingKind::SelfWrapRoot;
    vn.consumer_funcs = node.consumers;
    vn.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Stack;
    vn.bx = is_gpu ? 64 : 1;
    vn.by = is_gpu ? 1 : 4;
    vn.vec_lanes = is_gpu ?
                       compute_gpu_vector_load_lanes(
                           node, ctx.target, ctx.hw, node.root_bounds[0].extent_est, 64) :
                       natural_vector_lanes(node, ctx.hw);
    vn.est_bytes = slice_bytes;
    // Strip outer `.parallel()` / `GPUBlock` annotations from `spec.stages` because
    // `SelfWrapRoot` nests `f` inside `wrap`'s outer parallel/threadblock loop.
    // On GPU, align pure init and scatter update thread counts with `vn.bx` (`64`)
    // so zero-init, shared atomics, and DRAM flush share one uniform CTA width.
    if (is_gpu) {
        if (!spec.stages.empty() && !node.root_bounds.empty()) {
            StageScheduleSpec &p_st = spec.stages[0];
            p_st.splits.clear();
            p_st.reorder_vars.clear();
            p_st.bindings.clear();
            p_st.fuses.clear();
            std::set<std::string> sw_used;
            for (const DimBound &db : node.root_bounds) {
                sw_used.insert(db.var);
            }
            const std::string p_xo = make_unique_var("pg_sw_pxo", sw_used);
            const std::string p_xi = make_unique_var("pg_sw_pxi", sw_used);
            p_st.splits.push_back(SplitDirective{
                node.root_bounds[0].var, p_xo, p_xi, vn.bx, TailStrategy::GuardWithIf, false});
            p_st.reorder_vars.push_back(p_xi);
            p_st.reorder_vars.push_back(p_xo);
            for (size_t d = 1; d < node.root_bounds.size(); ++d) {
                p_st.reorder_vars.push_back(node.root_bounds[d].var);
            }
            p_st.bindings.push_back(LoopBinding{p_xi, LoopAnnotation::GPUThread, false});
            if (node.root_bounds[0].extent_est <= vn.bx * 4) {
                p_st.bindings.push_back(LoopBinding{p_xo, LoopAnnotation::Unroll, false});
            }
        }
        for (size_t si = 1; si < spec.stages.size(); ++si) {
            StageScheduleSpec &u_st = spec.stages[si];
            for (LoopBinding &lb : u_st.bindings) {
                if (lb.annotation == LoopAnnotation::GPUBlock ||
                    lb.annotation == LoopAnnotation::Parallel) {
                    lb.annotation = LoopAnnotation::Serial;
                } else if (lb.annotation == LoopAnnotation::GPULane) {
                    lb.annotation = LoopAnnotation::GPUThread;
                    for (SplitDirective &sp : u_st.splits) {
                        if (sp.inner_var == lb.var && sp.is_rvar) {
                            sp.factor = vn.bx;
                        }
                    }
                }
            }
        }
    } else {
        for (StageScheduleSpec &inner_st : spec.stages) {
            for (SplitDirective &sp : inner_st.splits) {
                if (!sp.is_rvar && !node.root_bounds.empty() &&
                    sp.old_var == node.root_bounds.back().var) {
                    sp.factor = (std::max)(1, vn.by);
                }
            }
            for (LoopBinding &lb : inner_st.bindings) {
                if (lb.annotation == LoopAnnotation::Parallel ||
                    lb.annotation == LoopAnnotation::GPUBlock) {
                    lb.annotation = LoopAnnotation::Serial;
                }
            }
        }
    }
    spec.stagings.push_back(std::move(vn));
}

}  // namespace

// True when `stage` binds `var` to `LoopAnnotation::Unroll`.
bool is_unrolled(const StageScheduleSpec &stage, const std::string &var) {
    for (const LoopBinding &lb : stage.bindings) {
        if (lb.var == var && lb.annotation == LoopAnnotation::Unroll) {
            return true;
        }
    }
    return false;
}

// Extends `vars` with the operands of every `stage` fuse whose fused loop is in `vars`
// (three passes cover fuse chains up to three levels deep).
void close_over_fuses(std::set<std::string> &vars, const StageScheduleSpec &stage) {
    for (int pass = 0; pass < 3; ++pass) {
        for (const FuseDirective &fd : stage.fuses) {
            if (vars.count(fd.fused_var)) {
                vars.insert(fd.var1);
                vars.insert(fd.var2);
            }
        }
    }
}

// Invariant 2 & Invariant 9 (Uniform `.in()` Edge Staging & Boundary-Clamp Amortization).
// Approach: Evaluates producer->consumer read edge reuse uniformly across raw `Input<Buffer>`
//   wrappers (`is_wrapper && producers.empty()`) and boundary-clamp wrappers (`has_boundary_clamp_select`)
//   inside consumer `RVar` chunk (`pg_ro`) or block scopes on both GPU (`GPUShared`) and CPU (`Stack`).
// Key Points:
//   - Credits both DRAM byte reuse (`block_evals / panel_pts >= gpu_shared_stage_min_reuse`) and
//     eliminated multi-tap boundary-clamp ALU ops (`(taps - 1) * alu_ops / bpp >= clamp_stage_min_saved_ops_per_byte`).
//   - Inputs: `state`, `dag`, `node`, `read_sites`, `alu_ops`, `distinct_taps`, `cpu_cfg`, `gpu_cfg`, `gtune`.
//   - Outputs: true when `node` should NOT be inlined so it can stage into L1/`GPUShared`.
bool should_stage_wrapper_edge_panel(const PlacementState &state,
                                     const PlacementContext &ctx,
                                     const FuncNode &node,
                                     const std::vector<std::pair<int, int>> &read_sites,
                                     int64_t alu_ops,
                                     int64_t distinct_taps) {
    // Invariant 9: Multi-tap boundary-clamp wrapper amortization when materialization is requested
    // (skipped on `enable_async_ring` so boundary clamps fuse into the async producer thread).
    if (node.has_boundary_clamp_select && (distinct_taps >= 2 || read_sites.size() > 1) &&
        !state.allow_inline && !ctx.cpu_cfg.enable_async_ring) {
        const double saved_ops_per_byte =
            static_cast<double>((std::max)(int64_t{1}, distinct_taps - 1) * (std::max)(int64_t{1}, alu_ops)) /
            static_cast<double>((std::max)(1, node.bytes_per_point));
        if (saved_ops_per_byte >= ctx.gtune.clamp_stage_min_saved_ops_per_byte) {
            return true;
        }
    }

    if (!(node.is_wrapper && node.producers.empty()) || read_sites.size() != 1) {
        return false;
    }
    const auto [c_idx, c_stage] = read_sites[0];
    if (c_idx < 0 || c_idx >= static_cast<int>(state.stage_scopes.size()) ||
        c_stage < 1 || c_stage >= static_cast<int>(state.stage_scopes[c_idx].size())) {
        return false;
    }

    const bool is_gpu = ctx.caps.is_gpu;
    if (is_gpu && !ctx.gpu_cfg.stage_rvar_in_shared) {
        return false;
    }
    if (!is_gpu && ctx.cpu_cfg.rvar_chunk <= 0) {
        return false;
    }

    const auto &cpath = state.stage_scopes[c_idx][c_stage];
    bool seen_outer = false;
    int block_pos = -1;
    int rvar_pos = -1;
    for (int k = 0; k < static_cast<int>(cpath.size()); ++k) {
        if (is_gpu && cpath[k].annotation == LoopAnnotation::GPUBlock) {
            seen_outer = true;
            block_pos = k;
        } else if (!is_gpu && cpath[k].annotation == LoopAnnotation::Parallel) {
            seen_outer = true;
        }
        if (is_gpu && (cpath[k].annotation == LoopAnnotation::GPUThread ||
                       cpath[k].annotation == LoopAnnotation::GPULane)) {
            break;
        }
        if (!is_gpu && cpath[k].annotation == LoopAnnotation::Vectorize) {
            break;
        }
        if (seen_outer && cpath[k].is_rvar && !cpath[k].origin_rvar.empty()) {
            rvar_pos = k;
        }
    }
    if (rvar_pos < 0 && !(is_gpu && block_pos >= 0)) {
        return false;
    }

    const FuncNode &cnode = ctx.dag.nodes[c_idx];
    std::map<std::string, int64_t> fixed_rv;
    if (rvar_pos >= 0) {
        for (int k = 0; k <= rvar_pos; ++k) {
            if (cpath[k].func_name == cnode.name && cpath[k].is_rvar && !cpath[k].origin_rvar.empty()) {
                fixed_rv[cpath[k].origin_rvar] = cpath[k].step_extent;
            }
        }
    }
    const std::vector<int64_t> panel_box = compute_exact_producer_box_extents(
        ctx.dag, node, cnode, state.outer_box_of[c_idx], rvar_pos >= 0 ? &fixed_rv : nullptr);
    const uint64_t panel_bytes = compute_box_bytes(node, panel_box);
    const uint64_t cap_bytes = is_gpu ?
                                   state.budgets.gpu_shared_budget :
                                   state.budgets.stack_budget;
    if (panel_bytes == 0 || panel_bytes > cap_bytes) {
        return false;
    }
    const uint64_t panel_pts = (std::max)(uint64_t{1}, panel_bytes / (std::max)(1, node.bytes_per_point));
    uint64_t tile_evals = 1;
    for (int64_t ce : state.outer_box_of[c_idx]) {
        tile_evals *= static_cast<uint64_t>((std::max)(int64_t{1}, ce));
    }
    if (rvar_pos >= 0) {
        for (const auto &kv : fixed_rv) {
            tile_evals *= static_cast<uint64_t>((std::max)(int64_t{1}, kv.second));
        }
    } else if (const StageAnalysis *csa = find_stage_analysis(cnode, c_stage)) {
        for (const DimBound &rv : csa->rvars) {
            tile_evals *= static_cast<uint64_t>((std::max)(int64_t{1}, rv.extent_est));
        }
    }
    return static_cast<double>(tile_evals) >=
           ctx.gtune.gpu_shared_stage_min_reuse * static_cast<double>(panel_pts);
}

// Configures `storage_order` (for gather-read LUTs/grids) and SIMD row alignment on
// internal materialized buffers. Mutates `spec.storage_order`, `spec.align_dim_var`,
// and `spec.align_modulus`.
void configure_internal_storage_layout(const PlacementState &state,
                                       const PlacementContext &ctx,
                                       int idx,
                                       FuncScheduleSpec &spec,
                                       const FuncNode &node,
                                       bool gather_out) {
    if (node.is_output || is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
        return;
    }

    std::vector<std::string> p_args = get_pure_storage_args(node);
    if (p_args.size() < 2) {
        return;
    }

    // Extension 1: When `prefer_reuse_axis` selects a non-zero pure axis `d*` as the SIMD vector
    // axis on an internal allocation (e.g. `conv(x, y, c, n)` vectorized along `c`), permute `d*`
    // first in memory so both Stage 0 initialization and Stage 1 FMA updates execute unit-stride.
    if (!ctx.caps.is_gpu && ctx.cpu_cfg.prefer_reuse_axis && ctx.gtune.enable_reuse_matrix_axis &&
        node.preferred_reuse_lane_dim >= 1 &&
        static_cast<size_t>(node.preferred_reuse_lane_dim) < p_args.size() &&
        spec.storage_order.empty()) {
        spec.storage_order.push_back(p_args[node.preferred_reuse_lane_dim]);
        for (size_t i = 0; i < p_args.size(); ++i) {
            if (static_cast<int>(i) != node.preferred_reuse_lane_dim) {
                spec.storage_order.push_back(p_args[i]);
            }
        }
    }

    // Reorder storage only for data-dependent trilinear/LUT gathers so neighboring taps share
    // cache lines; reordering planar stages vectorized along `x` would turn unit-stride SIMD
    // into strided gathers/scatters.
    if (spec.storage_order.empty() && gather_out && p_args.size() >= 3 &&
        node.root_bounds.size() == p_args.size()) {
        std::vector<int> small_dims;
        std::vector<int> spatial_dims;
        for (int i = 0; i < static_cast<int>(p_args.size()); ++i) {
            if (node.root_bounds[i].extent_est <= ctx.gtune.gather_reorder_max_small_extent) {
                small_dims.push_back(i);
            } else {
                spatial_dims.push_back(i);
            }
        }
        if (!small_dims.empty() && !spatial_dims.empty() && small_dims[0] != 0) {
            for (int idx_d : small_dims) {
                spec.storage_order.push_back(p_args[idx_d]);
            }
            for (int idx_d : spatial_dims) {
                spec.storage_order.push_back(p_args[idx_d]);
            }
        }
    }

    if (ctx.caps.is_gpu) {
        if (spec.memory_type == MemoryType::GPUShared &&
            idx >= 0 && static_cast<size_t>(idx) < state.outer_box_of.size() &&
            !state.outer_box_of[idx].empty()) {
            const std::string &inner_s = spec.storage_order.empty() ? p_args[0] : spec.storage_order[0];
            const int pad_mod = compute_coprime_stride_modulus(
                node, state.outer_box_of[idx], /*is_gpu_shared=*/true, 1, ctx.hw, ctx.gtune);
            if (pad_mod > 0) {
                spec.align_dim_var = inner_s;
                spec.align_modulus = pad_mod;
            }
        }
        return;
    }

    const int v_lanes = natural_vector_lanes(node, ctx.hw);
    const std::string &inner_storage = spec.storage_order.empty() ? p_args[0] : spec.storage_order[0];
    int64_t inner_ext = 64;
    for (const DimBound &rb : node.root_bounds) {
        if (rb.var == inner_storage) {
            inner_ext = rb.extent_est;
            break;
        }
    }
    if (v_lanes >= 2 && inner_ext >= v_lanes) {
        spec.align_dim_var = inner_storage;
        const std::vector<int64_t> *active_box =
            (spec.placement != PlacementKind::ComputeRoot &&
             idx >= 0 && static_cast<size_t>(idx) < state.yi_box_of.size() &&
             !state.yi_box_of[idx].empty()) ?
                &state.yi_box_of[idx] :
                nullptr;
        spec.align_modulus = (active_box != nullptr && spec.storage_order.empty()) ?
                                 compute_coprime_stride_modulus(
                                     node, *active_box, /*is_gpu_shared=*/false, v_lanes, ctx.hw, ctx.gtune) :
                                 v_lanes;
    }
}

// Propagate `never_partition_all` from heavy `mux` / high-ALU `ComputeAt` stages onto their
// enclosing `ComputeRoot` host so `PartitionLoops` does not clone 100-branch loops 3x.
void propagate_never_partition_all(ScheduleTree &tree, const FuncGraphInfo &dag, const Subgraph &sg) {
    for (int idx : sg.func_indices) {
        const FuncScheduleSpec &fs = tree.funcs[idx];
        if (!fs.never_partition_all || fs.placement == PlacementKind::ComputeRoot ||
            fs.compute_at_func.empty()) {
            continue;
        }
        if (const FuncNode *hn = dag.find_node(fs.compute_at_func)) {
            if (tree.funcs[hn->topo_index].placement == PlacementKind::ComputeRoot) {
                tree.funcs[hn->topo_index].never_partition_all = true;
            }
        }
    }
}

// Privatizes a scatter reduction via `SelfWrapRoot` (into `GPUShared` for spatially-pure
// multi-D GPU scatters, or per-slice `Stack`/`GPUShared` otherwise).
void try_attach_self_wrap_scatter(const PlacementState &state,
                                  const PlacementContext &ctx,
                                  const FuncNode &node,
                                  FuncScheduleSpec &spec) {
    const bool is_gpu = ctx.caps.is_gpu;
    const bool want_self_wrap =
        !node.is_output && !is_extern_func(node) && node.num_tuple_elements == 1 &&
        node.root_bounds.size() >= 2 &&
        (is_gpu ? ctx.gpu_cfg.self_wrap_scatter : ctx.cpu_cfg.self_wrap_scatter);
    if (!want_self_wrap) {
        return;
    }
    const bool is_scatter_fn = std::any_of(node.stages.begin(), node.stages.end(),
                                           [](const StageAnalysis &sa) { return sa.has_scatter_store; });
    if (!is_scatter_fn) {
        return;
    }
    int scatter_dim = 0;
    bool dims01_pure = false;
    if (node.stages.size() >= 2 && node.stages[0].is_pure &&
        node.stages[1].algebra.scatter.has_value()) {
        const ScatterTrait &sc = *node.stages[1].algebra.scatter;
        const size_t n_pargs = get_pure_storage_args(node).size();
        if (n_pargs >= 3) {
            auto has_pure = [&](int d) {
                return std::find(sc.pure_tileable_dims.begin(),
                                 sc.pure_tileable_dims.end(),
                                 d) != sc.pure_tileable_dims.end();
            };
            dims01_pure = has_pure(0) && has_pure(1);
            for (int d = 0; d < static_cast<int>(n_pargs); ++d) {
                if (!has_pure(d)) {
                    scatter_dim = d;
                    break;
                }
            }
        }
    }

    const uint64_t cap_b = is_gpu ? state.budgets.gpu_shared_budget :
                                    state.budgets.stack_budget;
    if (is_gpu && dims01_pure && scatter_dim >= 2 &&
        node.root_bounds.size() >= 3) {
        self_wrap_gpu_spatial_scatter(node, spec, scatter_dim, cap_b);
    } else {
        self_wrap_scatter_slices(ctx, node, spec, cap_b);
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
