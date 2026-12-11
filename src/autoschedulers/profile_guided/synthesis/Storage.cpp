#include "synthesis/Storage.h"

#include "analysis/Dataflow.h"
#include "analysis/Fusion.h"
#include "schedule/Guards.h"
#include "synthesis/TensorTiler.h"
#include "synthesis/Tiling.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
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

// Largest scanline span folded into an explicit `fold_storage` ring.
constexpr int64_t kMaxExplicitFoldRows = 128;

// `(z, c)` cells in `GPUShared` via `SelfWrapRoot` so `atomic()` hits shared memory while keeping
// `(x, y, z, c)` DRAM coalesced. `scatter_dim` is the data-dependent (non-tileable) pure dim.
void self_wrap_gpu_spatial_scatter(const FuncNode &node, FuncScheduleSpec &spec, int scatter_dim, uint64_t cap_b) {
    const int64_t b0 = (std::max)(int64_t{1}, node.root_bounds[0].extent_est);
    const int64_t b1 = (std::max)(int64_t{1}, node.root_bounds[1].extent_est);
    const uint64_t cell_bytes = static_cast<uint64_t>(
        (node.estimated_root_bytes + b0 * b1 - 1) / (b0 * b1));
    const int x_tile = (b0 >= 16 && (b0 % 4) == 0 && cell_bytes * 4 <= cap_b / 2) ? 4 : 1;
    const uint64_t tile_bytes = cell_bytes * static_cast<uint64_t>(x_tile);
    if (cell_bytes == 0 || tile_bytes > cap_b / 2 || b0 * b1 < 64) {
        return;
    }
    StagingSpec vn;
    vn.kind = StagingKind::SelfWrapRoot;
    vn.consumer_funcs = node.consumers;
    vn.memory_type = MemoryType::GPUShared;
    vn.bx = 16;
    vn.by = 1;
    vn.vec_lanes = 1;
    vn.reg_unroll_x = scatter_dim;
    vn.reg_unroll_y = x_tile;
    vn.est_bytes = tile_bytes;

    if (!spec.stages.empty()) {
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
            node.root_bounds[0].var, p_xo, p_xi, x_tile, TailStrategy::GuardWithIf, false});
        const std::string p_zo = make_unique_var("pg_sw_pzo", sw_used);
        const std::string p_zi = make_unique_var("pg_sw_pzi", sw_used);
        p_st.splits.push_back(SplitDirective{
            node.root_bounds[scatter_dim].var, p_zo, p_zi, vn.bx, TailStrategy::GuardWithIf, false});
        std::string p_co;
        std::string p_ci;
        if (node.root_bounds.size() >= 4 &&
            node.root_bounds.back().extent_est >= 2 &&
            node.root_bounds.back().extent_est <= 4 &&
            scatter_dim != static_cast<int>(node.root_bounds.size()) - 1) {
            const int c_ext = static_cast<int>(node.root_bounds.back().extent_est);
            p_co = make_unique_var("pg_sw_pco", sw_used);
            p_ci = make_unique_var("pg_sw_pci", sw_used);
            p_st.splits.push_back(SplitDirective{
                node.root_bounds.back().var, p_co, p_ci, c_ext, TailStrategy::GuardWithIf, false});
            p_st.bindings.push_back(LoopBinding{p_ci, LoopAnnotation::Unroll, false});
        }
        if (!p_ci.empty()) {
            p_st.reorder_vars.push_back(p_ci);
        }
        p_st.reorder_vars.push_back(p_xi);
        p_st.reorder_vars.push_back(p_zi);
        p_st.reorder_vars.push_back(p_zo);
        if (!p_co.empty()) {
            p_st.reorder_vars.push_back(p_co);
        }
        p_st.reorder_vars.push_back(p_xo);
        for (size_t d = 1; d < node.root_bounds.size(); ++d) {
            if (static_cast<int>(d) == scatter_dim ||
                (!p_ci.empty() && d + 1 == node.root_bounds.size())) {
                continue;
            }
            p_st.reorder_vars.push_back(node.root_bounds[d].var);
        }
        p_st.bindings.push_back(LoopBinding{p_xi, LoopAnnotation::GPUThread, false});
        p_st.bindings.push_back(LoopBinding{p_zi, LoopAnnotation::GPUThread, false});
    }
    for (size_t si = 1; si < spec.stages.size(); ++si) {
        StageScheduleSpec &u_st = spec.stages[si];
        for (SplitDirective &sp : u_st.splits) {
            if (!sp.is_rvar && sp.old_var == node.root_bounds[0].var) {
                sp.factor = (std::min)(sp.factor, x_tile);
            }
        }
        for (LoopBinding &lb : u_st.bindings) {
            if (lb.annotation == LoopAnnotation::GPUBlock ||
                lb.annotation == LoopAnnotation::Parallel) {
                lb.annotation = LoopAnnotation::Serial;
            }
        }
    }
    spec.stagings.push_back(std::move(vn));
}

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

// Privatizes per-row/per-slice scatter/histogram accumulations (`hist_rows`, `histogram`) into
// an L1 `Stack` (CPU) or `GPUShared` (GPU) `SelfWrapRoot` virtual node via `f.in()`, flushing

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

// Extracts the effective `(bx, by)` `GPUThread`/`GPULane` extents actually emitted on `cspec`'s
// Stage 0 (accounting for small-grid occupancy shrinking in `apply_gpu_root_tiling`).
std::pair<int, int> extract_effective_gpu_threads(const FuncScheduleSpec &cspec,
                                                  const GPUCandidateConfig &fallback_cfg) {
    int eff_bx = (std::max)(2, fallback_cfg.bx);
    int eff_by = (std::max)(2, fallback_cfg.by);
    if (cspec.stages.empty()) {
        return {eff_bx, eff_by};
    }
    const StageScheduleSpec &st0 = cspec.stages[0];
    std::vector<std::string> thread_vars;
    for (const LoopBinding &lb : st0.bindings) {
        if (lb.annotation == LoopAnnotation::GPUThread ||
            lb.annotation == LoopAnnotation::GPULane) {
            thread_vars.push_back(lb.var);
        }
    }
    auto find_var_ext = [&](const std::string &vname) -> int {
        for (const SplitDirective &sp : st0.splits) {
            if (sp.inner_var == vname) {
                return sp.factor;
            }
        }
        // When coarsened (`split(dx, bx_var, txf, bx*cx)` + `split(txf, tx_var, txi_var, cx)`),
        // `tx_var` is `sp.outer_var` of the inner split (`txf / cx`).
        for (const SplitDirective &sp_in : st0.splits) {
            if (sp_in.outer_var == vname && sp_in.factor >= 1) {
                for (const SplitDirective &sp_out : st0.splits) {
                    if (sp_out.inner_var == sp_in.old_var && sp_out.factor >= sp_in.factor) {
                        return sp_out.factor / sp_in.factor;
                    }
                }
            }
        }
        return 0;
    };
    if (!thread_vars.empty()) {
        const int bx0 = find_var_ext(thread_vars[0]);
        if (bx0 >= 2) {
            eff_bx = bx0;
        }
    }
    if (thread_vars.size() >= 2) {
        int by_prod = 1;
        for (size_t ti = 1; ti < thread_vars.size(); ++ti) {
            const int bk = find_var_ext(thread_vars[ti]);
            if (bk >= 1) {
                by_prod *= bk;
            }
        }
        eff_by = (std::max)(1, by_prod);
    } else if (thread_vars.size() == 1) {
        eff_by = 1;
    }
    return {eff_bx, eff_by};
}

// Adapts `(bx, by)` and `vec_lanes` for a cooperative `.in()` `GPUShared` panel of width `panel_ext0`
// without ever growing `out_bx > host_bx` or `out_by > host_by` (which would bloat `FuseGPUThreadLoops`
// `blockDim` and leave whole warps idle behind `if (thread_id < ...)` predicates during compute!).
void adapt_gpu_shared_in_threads(const FuncNode &node,
                                 const Target &target,
                                 const HardwareProfile &hw,
                                 int64_t panel_ext0,
                                 int host_bx,
                                 int host_by,
                                 int &out_bx,
                                 int &out_by,
                                 int &out_vec) {
    out_bx = (std::max)(2, host_bx);
    out_by = (std::max)(1, host_by);
    if (panel_ext0 >= 2 && panel_ext0 < out_bx) {
        out_bx = static_cast<int>(panel_ext0);
    }
    out_vec = compute_gpu_vector_load_lanes(node, target, hw, panel_ext0, out_bx);
    // If the panel width `panel_ext0` is too narrow for `out_bx * vec_lanes` (`out_vec == 1`, e.g.
    // `16`-channel `cp.async` tile with `out_bx == 16`), choose the `cand_bx <= out_bx` that maximizes
    // `cand_vec` so 128-bit `float4` global->shared transfers fire. When `out_vec >= 2` is already
    // achieved at `out_bx`, keep `out_bx` intact so peer `compute_with` panels retain matching thread layouts.
    if (out_vec == 1 && panel_ext0 >= 4) {
        int best_bx = out_bx;
        int best_vec = out_vec;
        for (int cand_bx = out_bx / 2; cand_bx >= 2; cand_bx /= 2) {
            const int cand_vec = compute_gpu_vector_load_lanes(node, target, hw, panel_ext0, cand_bx);
            if (cand_vec > best_vec) {
                best_vec = cand_vec;
                best_bx = cand_bx;
            }
        }
        out_bx = best_bx;
        out_vec = best_vec;
    }
}

// Extension 4 (`MemoryType::GPUSharedAsync` `cp.async` Legality Verifier).
// Approach: Upgrades a `StagingSpec` (`WrapEdge`) from `MemoryType::GPUShared` to
//   `MemoryType::GPUSharedAsync` on CUDA `sm_80+` only when all `CodeGen_PTX_Dev::codegen_async_copy`
//   preconditions hold:
//   (1) `target` has CUDA capability >= 80 and `gpu_cfg.use_async_shared_copy` is enabled;
//   (2) `node` is a single-tuple global-memory source (`ComputeRoot` internal allocation, or a pure
//       raw `Call::Image` wrapper with identity pure-variable arguments and constant-one predicate);
//   (3) transaction width `elem_bytes * vec_lanes` is 4, 8, or 16 bytes; and
//   (4) loads/stores are unpredicated and row-stride aligned (`vec_lanes == 1` for 4B/8B elements,
//       or exact constant divisibility of `box_ext0` and `align_modulus` by `vec_lanes`).
void try_upgrade_to_gpu_shared_async(const FuncNode &node,
                                     const FuncNode &anchor_node,
                                     PlacementKind node_placement,
                                     const std::vector<int64_t> &box_extents,
                                     const Target &target,
                                     const GPUCandidateConfig &gpu_cfg,
                                     const GrammarConfig &gtune,
                                     StagingSpec &ss) {
    const std::vector<AsyncCopySpec> async_units =
        HardwareCapabilities::async_copy_units_for(target, gtune.enable_gpu_shared_async);
    if (!gpu_cfg.use_async_shared_copy || async_units.empty() ||
        node.num_tuple_elements != 1 || node.has_boundary_clamp_select || is_extern_func(node)) {
        return;
    }
    const AsyncCopySpec &dma = async_units.front();

    bool valid_global_source = (node_placement == PlacementKind::ComputeRoot);
    if (!valid_global_source && node.is_wrapper && node.producers.empty() &&
        node.stages.size() == 1) {
        valid_global_source = node.stages[0].algebra.branch_folding.is_identity_image_wrapper;
    }
    if (!valid_global_source) {
        return;
    }

    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const int64_t ext0 = !box_extents.empty() ? box_extents[0] : 1;
    if (ext0 < 4) {
        return;
    }
    const bool anchor_dim0_const =
        (!anchor_node.root_bounds.empty() && anchor_node.root_bounds[0].is_constant) ||
        (!node.root_bounds.empty() && node.root_bounds[0].is_constant);

    if (dma.can_transfer_vector(elem_bytes, ss.vec_lanes, ext0, ss.bx, anchor_dim0_const)) {
        if (ss.align_modulus > 0 && (ss.align_modulus % ss.vec_lanes) != 0) {
            ss.align_modulus = ((ss.align_modulus + ss.vec_lanes - 1) / ss.vec_lanes) * ss.vec_lanes;
        }
        ss.memory_type = dma.memory_type;
        return;
    }

    if (dma.can_transfer_scalar(elem_bytes)) {
        ss.vec_lanes = 1;
        ss.memory_type = dma.memory_type;
    }
}

// Extracts per-thread consumer subtile extents and tracks which dimensions have compile-time
// constant upper bounds (`root_bounds[d].is_constant` or split/bound by a constant factor).
void compute_gpu_per_thread_consumer_box(const FuncNode &cnode,
                                         const FuncScheduleSpec &cspec,
                                         const std::vector<int64_t> &outer_box,
                                         const GPUCandidateConfig &eff_gpu_cfg,
                                         std::vector<int64_t> &c_tbox_out,
                                         std::vector<bool> &c_dim_const_out) {
    c_tbox_out = outer_box;
    c_dim_const_out.assign(cnode.root_bounds.size(), false);
    for (size_t d = 0; d < cnode.root_bounds.size(); ++d) {
        c_dim_const_out[d] = cnode.root_bounds[d].is_constant ||
                             (d < c_tbox_out.size() && c_tbox_out[d] <= 1);
    }
    if (cspec.stages.empty()) {
        if (!c_tbox_out.empty()) {
            c_tbox_out[0] = (std::max)(1, eff_gpu_cfg.coarsen_x);
            c_dim_const_out[0] = true;
        }
        if (c_tbox_out.size() >= 2) {
            c_tbox_out[1] = (std::max)(1, eff_gpu_cfg.coarsen_y);
            c_dim_const_out[1] = true;
        }
        return;
    }

    const StageScheduleSpec &st0 = cspec.stages[0];
    if (cspec.placement == PlacementKind::ComputeAt &&
        cspec.memory_type == MemoryType::Register) {
        // A `ComputeAt(..., GPUThread)` `Register` consumer already runs per thread; its per-thread
        // box comes from its own `bound_extents` / unrolled splits rather than block `outer_box`.
        for (size_t d = 0; d < cnode.root_bounds.size() && d < c_tbox_out.size(); ++d) {
            const std::string &vname = cnode.root_bounds[d].var;
            bool resolved = false;
            for (const BoundExtentSpec &be : cspec.bound_extents) {
                if (be.dim_var == vname && be.extent >= 1) {
                    c_tbox_out[d] = be.extent;
                    c_dim_const_out[d] = true;
                    resolved = true;
                    break;
                }
            }
            if (!resolved) {
                for (const SplitDirective &sp : st0.splits) {
                    if (!sp.is_rvar && sp.old_var == vname && sp.factor >= 1 &&
                        is_unrolled(st0, sp.inner_var)) {
                        c_tbox_out[d] = sp.factor;
                        c_dim_const_out[d] = true;
                        resolved = true;
                        break;
                    }
                }
            }
            if (!resolved && c_tbox_out[d] <= 1) {
                c_dim_const_out[d] = true;
            }
        }
        return;
    }

    std::set<std::string> parallel_vars;
    for (const LoopBinding &lb : st0.bindings) {
        if (lb.annotation == LoopAnnotation::GPUBlock ||
            lb.annotation == LoopAnnotation::GPUThread ||
            lb.annotation == LoopAnnotation::GPULane) {
            parallel_vars.insert(lb.var);
        }
    }
    close_over_fuses(parallel_vars, st0);

    for (size_t d = 0; d < cnode.root_bounds.size() && d < c_tbox_out.size(); ++d) {
        const std::string &vname = cnode.root_bounds[d].var;
        if (parallel_vars.count(vname)) {
            c_tbox_out[d] = 1;
            c_dim_const_out[d] = true;
            continue;
        }
        for (const SplitDirective &sp : st0.splits) {
            if (sp.is_rvar || sp.old_var != vname) {
                continue;
            }
            if (parallel_vars.count(sp.inner_var)) {
                c_tbox_out[d] = 1;
                c_dim_const_out[d] = true;
                break;
            }
            if (parallel_vars.count(sp.outer_var)) {
                int sub_ext = sp.factor;
                for (const SplitDirective &sp2 : st0.splits) {
                    if (sp2.is_rvar || sp2.old_var != sp.inner_var) {
                        continue;
                    }
                    if (parallel_vars.count(sp2.outer_var)) {
                        sub_ext = sp2.factor;
                        break;
                    }
                    if (parallel_vars.count(sp2.inner_var)) {
                        sub_ext = (sp.factor + (std::max)(1, sp2.factor) - 1) / (std::max)(1, sp2.factor);
                        break;
                    }
                }
                c_tbox_out[d] = (std::max)(1, sub_ext);
                c_dim_const_out[d] = true;
                break;
            }
        }
    }
}

// Extension 1 (Two-Level `.in().in()` Shared/Stack -> Register Vector Staging).
namespace {

struct RegisterStagingEdgeTraits {
    bool rvar_indexes_dim0 = false;
    bool has_2d_stencil_window = false;
};

// Classifies whether `cnode` reads `node` via an RVar-indexed contiguous dimension 0 or a
// 2D >=3x3 stencil window (including multi-hop stencils through `ComputeInline` intermediates).
RegisterStagingEdgeTraits classify_register_staging_edge(const FuncGraphInfo &dag,
                                                         const FuncNode &node,
                                                         const FuncNode &cnode) {
    RegisterStagingEdgeTraits traits;
    bool matched_direct_edge = false;
    for (const EdgeFootprint &ef : cnode.incoming_edges) {
        if (ef.producer_name != node.name) {
            continue;
        }
        matched_direct_edge = true;
        if (ef.binds_rvar_to_pure_dim &&
            !node.root_bounds.empty() && node.root_bounds[0].extent_est >= 4) {
            traits.rvar_indexes_dim0 = true;
        }
        if (ef.stencil_span_per_dim.size() >= 2 &&
            ef.stencil_span_per_dim[0] >= 3 && ef.stencil_span_per_dim[1] >= 3) {
            traits.has_2d_stencil_window = true;
        }
    }
    if (!matched_direct_edge && !cnode.root_bounds.empty() && node.root_bounds.size() >= 2) {
        std::vector<int64_t> unit_box(cnode.root_bounds.size(), 1);
        std::vector<int64_t> unit_pbox = compute_exact_producer_box_extents(dag, node, cnode, unit_box);
        if (unit_pbox.size() >= 2 && unit_pbox[0] >= 3 && unit_pbox[1] >= 3) {
            traits.has_2d_stencil_window = true;
        }
    }
    return traits;
}

// Attaches `bound_extent` only on statically provable dimensions so GPU PTX kernels never emit
// unprovable host-only runtime assertion calls.
void populate_register_stage_bound_extents(StagingSpec &ss,
                                           const FuncNode &node,
                                           const std::vector<int64_t> &reg_box,
                                           const std::vector<int64_t> &c_tbox,
                                           const std::vector<bool> &c_dim_const,
                                           bool always_bound_dim0) {
    ss.bound_extents.clear();
    for (size_t d = 0; d < reg_box.size() && d < node.root_bounds.size(); ++d) {
        if ((always_bound_dim0 && d == 0) || node.root_bounds[d].is_constant ||
            (d < c_dim_const.size() && c_dim_const[d] && c_tbox[d] <= 1)) {
            ss.bound_extents.push_back(BoundExtentSpec{
                node.root_bounds[d].var,
                static_cast<int>((std::max)(int64_t{1}, reg_box[d]))});
        }
    }
}

// Path 1: Reduction update stage with an inner unrolled RVar split (factor 2 or 4) indexing dim 0.
bool try_attach_rvar_register_load_stage_in(const FuncGraphInfo &dag,
                                            const FuncNode &node,
                                            const FuncNode &cnode,
                                            const FuncScheduleSpec &cspec,
                                            const std::vector<int64_t> &c_outer_box,
                                            const GPUCandidateConfig &gpu_cfg,
                                            const GrammarConfig &gtune,
                                            bool is_gpu_sh,
                                            const std::string &eff_anchor_fn,
                                            StagingSpec &ss) {
    for (const StageScheduleSpec &cst : cspec.stages) {
        if (cst.stage_index < 1) {
            continue;
        }
        for (const SplitDirective &sp : cst.splits) {
            if (!sp.is_rvar || (sp.factor != 2 && sp.factor != 4)) {
                continue;
            }
            if (!is_unrolled(cst, sp.inner_var) ||
                (eff_anchor_fn == cnode.name && sp.outer_var == ss.compute_at_var)) {
                continue;
            }
            if (is_gpu_sh) {
                if (node.root_bounds.size() > 4 || c_outer_box.empty()) {
                    return true;
                }
                std::vector<int64_t> c_tbox;
                std::vector<bool> c_dim_const;
                compute_gpu_per_thread_consumer_box(
                    cnode, cspec, c_outer_box, gpu_cfg, c_tbox, c_dim_const);
                std::map<std::string, int64_t> fixed_rv = {{sp.old_var, static_cast<int64_t>(sp.factor)}};
                const std::vector<int64_t> reg_box =
                    compute_exact_producer_box_extents(dag, node, cnode, c_tbox, &fixed_rv);
                const uint64_t reg_bytes = compute_box_bytes(node, reg_box);
                if (reg_box.empty() || reg_box[0] < sp.factor || reg_bytes == 0 ||
                    reg_bytes > static_cast<uint64_t>(gtune.gpu_thread_local_max_bytes)) {
                    return true;
                }
                populate_register_stage_bound_extents(
                    ss, node, reg_box, c_tbox, c_dim_const, /*always_bound_dim0=*/true);
                ss.reg_unroll_x = static_cast<int>((std::max)(int64_t{1}, reg_box[0] / sp.factor));
                ss.reg_unroll_y = reg_box.size() >= 2 ? static_cast<int>((std::max)(int64_t{1}, reg_box[1])) : 1;
            } else {
                ss.reg_unroll_x = 1;
                ss.reg_unroll_y = 1;
            }
            ss.stage_loads_in_registers = true;
            ss.reg_compute_at_var = sp.outer_var;
            ss.reg_vec_lanes = sp.factor;
            if (ss.memory_type == MemoryType::Register) {
                ss.anchor_func = cnode.name;
                ss.compute_at_var = sp.outer_var;
            }
            return true;
        }
    }
    return false;
}

// Path 2: Pure 2D stencil consumer with unroll >= 4 staging per-thread tiles from GPUShared to registers.
void try_attach_stencil_register_load_stage_in(const FuncGraphInfo &dag,
                                               const FuncNode &node,
                                               const FuncNode &cnode,
                                               const FuncScheduleSpec &cspec,
                                               const std::vector<int64_t> &c_outer_box,
                                               const GPUCandidateConfig &gpu_cfg,
                                               const GrammarConfig &gtune,
                                               const std::string &eff_anchor_fn,
                                               StagingSpec &ss) {
    if (cspec.unroll_factor < 4 || cnode.stages.size() != 1 || cspec.stages.empty() ||
        c_outer_box.empty() || node.root_bounds.size() > 4) {
        return;
    }

    const StageScheduleSpec &st0 = cspec.stages[0];
    std::string inner_thread_var;
    for (const std::string &rv : st0.reorder_vars) {
        for (const LoopBinding &lb : st0.bindings) {
            if (lb.var == rv && (lb.annotation == LoopAnnotation::GPUThread ||
                                 lb.annotation == LoopAnnotation::GPULane)) {
                inner_thread_var = rv;
                break;
            }
        }
        if (!inner_thread_var.empty()) {
            break;
        }
    }
    std::string reg_anchor = cnode.name;
    if (inner_thread_var.empty() && cspec.placement == PlacementKind::ComputeAt &&
        cspec.memory_type == MemoryType::Register &&
        !cspec.compute_at_func.empty() && !cspec.compute_at_var.empty()) {
        reg_anchor = cspec.compute_at_func;
        inner_thread_var = cspec.compute_at_var;
    }
    if (inner_thread_var.empty() ||
        (reg_anchor == eff_anchor_fn && inner_thread_var == ss.compute_at_var)) {
        return;
    }

    std::vector<int64_t> c_tbox;
    std::vector<bool> c_dim_const;
    compute_gpu_per_thread_consumer_box(cnode, cspec, c_outer_box, gpu_cfg, c_tbox, c_dim_const);
    const std::vector<int64_t> reg_box = compute_exact_producer_box_extents(dag, node, cnode, c_tbox);
    const uint64_t reg_bytes = compute_box_bytes(node, reg_box);
    bool reg_dims_const = (reg_box.size() == node.root_bounds.size());
    if (reg_dims_const && c_dim_const.size() == node.root_bounds.size()) {
        for (size_t d = 0; d < reg_box.size(); ++d) {
            if (reg_box[d] > 1 && !node.root_bounds[d].is_constant && !c_dim_const[d]) {
                reg_dims_const = false;
                break;
            }
        }
    }
    if (!reg_dims_const || reg_bytes == 0 ||
        reg_bytes > static_cast<uint64_t>(gtune.gpu_thread_local_max_bytes)) {
        return;
    }

    const int elem_b = (std::max)(1, widest_output_type(node).bytes());
    ss.stage_loads_in_registers = true;
    ss.reg_compute_at_var = inner_thread_var;
    if (ss.memory_type == MemoryType::Register) {
        ss.anchor_func = reg_anchor;
        ss.compute_at_var = inner_thread_var;
    }
    ss.reg_vec_lanes = (elem_b <= 4) ? 2 : 1;
    ss.reg_unroll_x = static_cast<int>((std::max)(int64_t{1}, reg_box[0] / ss.reg_vec_lanes));
    ss.reg_unroll_y = reg_box.size() >= 2 ? static_cast<int>((std::max)(int64_t{1}, reg_box[1])) : 1;
    populate_register_stage_bound_extents(
        ss, node, reg_box, c_tbox, c_dim_const, /*always_bound_dim0=*/false);
}

}  // namespace

// Intent & outcome: Attaches `stage_loads_in_registers` onto a `WrapEdge` (`Stack` on CPU, or
//   unpaired `GPUShared`/`GPUSharedAsync` on GPU when full N-D `bound_extent` fits within
//   `gpu_thread_local_max_bytes`) whenever an associative reduction `cnode` has an inner unrolled
//   `RVar` split (`factor` in {2, 4}) indexing `node`'s contiguous dimension 0, or a coarsened 2D
//   stencil consumer reads from `GPUShared`.
void try_attach_register_load_stage_in(const FuncGraphInfo &dag,
                                       const FuncNode &node,
                                       const FuncNode &cnode,
                                       const FuncScheduleSpec &cspec,
                                       const std::vector<int64_t> &c_outer_box,
                                       const GPUCandidateConfig &gpu_cfg,
                                       const GrammarConfig &gtune,
                                       StagingSpec &ss) {
    if (!gtune.enable_two_level_in_staging || ss.kind != StagingKind::WrapEdge ||
        node.num_tuple_elements != 1 || !ss.compute_with_peer_func.empty()) {
        return;
    }
    const bool is_gpu_sh =
        (ss.memory_type == MemoryType::GPUShared || ss.memory_type == MemoryType::GPUSharedAsync);
    const RegisterStagingEdgeTraits traits = classify_register_staging_edge(dag, node, cnode);
    const std::string eff_anchor_fn = ss.effective_anchor_func();

    if (traits.rvar_indexes_dim0 &&
        try_attach_rvar_register_load_stage_in(
            dag, node, cnode, cspec, c_outer_box, gpu_cfg, gtune, is_gpu_sh, eff_anchor_fn, ss)) {
        return;
    }
    if (is_gpu_sh && traits.has_2d_stencil_window) {
        try_attach_stencil_register_load_stage_in(
            dag, node, cnode, cspec, c_outer_box, gpu_cfg, gtune, eff_anchor_fn, ss);
    }
}

// Folds monotonic sliding rings (including multi-octave upsampling pyramids and multi-stage
// stencil chains) into an explicit power-of-two `fold_storage` whenever the scanline warm-up
// span `yi_prod_box[1]` is at most `kMaxExplicitFoldRows`.
void try_fold_sliding_storage(FuncScheduleSpec &spec,
                              const PlacementContext &ctx,
                              const LatticeSite &site,
                              bool can_slide_func,
                              const std::vector<int64_t> &yi_prod_box,
                              int64_t max_span_y) {
    const FuncNode &node = ctx.dag.nodes[site.idx];
    const bool has_downsample_out = any_outgoing_edge(ctx.dag, node, [](const FuncNode &, const EdgeFootprint &ef) {
        return ef.is_downsample;
    });

    if (can_slide_func &&
        ctx.cpu_cfg.enable_explicit_fold &&
        !node.is_wrapper &&
        !has_downsample_out &&
        num_func_stages(node) <= 2 &&
        site.read_sites.size() <= 2) {
        std::vector<std::string> p_args = get_pure_storage_args(node);
        if (p_args.size() >= 2 && ctx.cpu_cfg.tile_y >= 4) {
            int64_t y_ext = node.root_bounds.size() > 1 ? node.root_bounds[1].extent_est : 0;
            int64_t y_safe = node.root_bounds.size() > 1 ?
                                 min_safe_extent_for_dim(node, ctx.trace, node.root_bounds[1]) :
                                 0;
            const int explicit_fold_k = next_power_of_two_int(
                (std::max)(yi_prod_box[1], max_span_y) + 1);
            if (yi_prod_box[1] >= 2 && yi_prod_box[1] <= kMaxExplicitFoldRows &&
                y_ext > explicit_fold_k * 2 &&
                y_safe > explicit_fold_k) {
                StorageFoldSpec fold;
                fold.dim_var = p_args[1];
                fold.factor = explicit_fold_k;
                fold.fold_forward = true;
                spec.fold_storage = fold;
            }
        }
    }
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

namespace {

struct ExternalGpuBlockAnchor {
    int root_host = -1;
    int consumer_idx = -1;
    const FuncNode *anchor_node = nullptr;
    std::string block_var;
    std::vector<std::string> consumer_names;
    size_t num_read_sites = 0;
};

// Finds the single enclosing `ComputeRoot` host and innermost `GPUBlock` scope shared by all
// subgraph read sites of external producer `ext_idx`. Returns false when none exists.
bool find_external_gpu_block_anchor(const PlacementState &state,
                                    const ScheduleTree &tree,
                                    const PlacementContext &ctx,
                                    int ext_idx,
                                    ExternalGpuBlockAnchor &out) {
    std::vector<std::pair<int, int>> sg_sites;
    for (const auto &rs : collect_effective_read_sites(ctx.dag, tree, ext_idx)) {
        if (state.sg_set.count(rs.first) > 0) {
            sg_sites.push_back(rs);
        }
    }
    if (sg_sites.empty()) {
        return false;
    }

    int common_rh = -1;
    std::set<std::string> unique_consumers;
    for (const auto &[sc_idx, _] : sg_sites) {
        const int s_rh = state.root_host_of[sc_idx] >= 0 ? state.root_host_of[sc_idx] : sc_idx;
        if (common_rh < 0) {
            common_rh = s_rh;
        } else if (common_rh != s_rh) {
            return false;
        }
        unique_consumers.insert(ctx.dag.nodes[sc_idx].name);
    }

    const auto [c_idx, c_st] = sg_sites[0];
    if (c_idx < 0 || c_idx >= static_cast<int>(state.stage_scopes.size()) ||
        c_st < 0 || c_st >= static_cast<int>(state.stage_scopes[c_idx].size()) ||
        state.outer_box_of[c_idx].empty()) {
        return false;
    }
    const auto &cpath = state.stage_scopes[c_idx][c_st];
    int blk_pos = -1;
    for (int k = 0; k < static_cast<int>(cpath.size()); ++k) {
        if (cpath[k].annotation == LoopAnnotation::GPUBlock) {
            blk_pos = k;
        }
    }
    const FuncNode *anchor_node = blk_pos >= 0 ? ctx.dag.find_node(cpath[blk_pos].func_name) : nullptr;
    if (blk_pos < 0 || anchor_node == nullptr) {
        return false;
    }

    out.root_host = common_rh;
    out.consumer_idx = c_idx;
    out.anchor_node = anchor_node;
    out.block_var = cpath[blk_pos].var_name;
    out.consumer_names.assign(unique_consumers.begin(), unique_consumers.end());
    out.num_read_sites = sg_sites.size();
    return true;
}

// Builds a `GPUShared` `WrapEdge` staging spec covering `box_extents` at `anchor`.
StagingSpec make_gpu_shared_wrap_spec(const FuncNode &enode,
                                      const ExternalGpuBlockAnchor &anchor,
                                      const std::vector<std::string> &consumers,
                                      const std::vector<int64_t> &box_extents,
                                      uint64_t bytes,
                                      const FuncScheduleSpec &root_spec,
                                      const PlacementContext &ctx) {
    const auto [eff_bx, eff_by] = extract_effective_gpu_threads(root_spec, ctx.gpu_cfg);
    StagingSpec vn;
    vn.kind = StagingKind::WrapEdge;
    vn.consumer_funcs = consumers;
    vn.anchor_func = anchor.anchor_node->name;
    vn.compute_at_var = anchor.block_var;
    vn.memory_type = MemoryType::GPUShared;
    vn.bx = eff_bx;
    vn.by = eff_by;
    const int64_t p_e0 = !box_extents.empty() ? box_extents[0] : 1;
    vn.vec_lanes = compute_gpu_vector_load_lanes(enode, ctx.target, ctx.hw, p_e0, eff_bx);
    vn.align_modulus = compute_coprime_stride_modulus(
        enode, box_extents, /*is_gpu_shared=*/true, vn.vec_lanes, ctx.hw, ctx.gtune);
    vn.est_bytes = bytes;
    return vn;
}

}  // namespace

// Extension 3 & 4: post-pass cross-subgraph brick staging into `GPUShared` / `GPUSharedAsync`
// for coarse sublinear external `ComputeRoot` producers (e.g. a low-resolution fitted grid),
// including bounded data-dependent gather halos.
void stage_external_producer_bricks(PlacementState &state,
                                    ScheduleTree &tree,
                                    const PlacementContext &ctx,
                                    const Subgraph &sg) {
    for (int ext_idx : sg.external_producer_indices) {
        if (ext_idx < 0 || static_cast<size_t>(ext_idx) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &enode = ctx.dag.nodes[ext_idx];
        FuncScheduleSpec &espec = tree.funcs[ext_idx];
        if (is_extern_func(enode) || espec.placement != PlacementKind::ComputeRoot ||
            !espec.stagings.empty()) {
            continue;
        }
        ExternalGpuBlockAnchor anchor;
        if (!find_external_gpu_block_anchor(state, tree, ctx, ext_idx, anchor)) {
            continue;
        }

        const FuncNode &cnode = ctx.dag.nodes[anchor.consumer_idx];
        const std::vector<int64_t> &c_box = state.outer_box_of[anchor.consumer_idx];

        if (any_outgoing_edge_has_gather(ctx.dag, enode)) {
            // Bounded gather halo staging through a `WrapEdge` (see `Fusion.h`).
            std::vector<int64_t> halo_box;
            uint64_t halo_bytes = 0;
            const uint64_t cur_peak =
                state.peak_gpu_shared_in_span(anchor.root_host, anchor.anchor_node->topo_index, anchor.root_host);
            const uint64_t rem_sh = state.budgets.gpu_shared_budget > cur_peak ?
                                        (state.budgets.gpu_shared_budget - cur_peak) :
                                        0ULL;
            if (can_stage_bounded_gather_halo(
                    ctx.dag, enode, cnode, c_box, rem_sh,
                    ctx.gtune.gpu_shared_stage_min_reuse, &halo_box, &halo_bytes)) {
                StagingSpec vn = make_gpu_shared_wrap_spec(
                    enode, anchor, anchor.consumer_names, halo_box, halo_bytes,
                    tree.funcs[anchor.root_host], ctx);
                espec.stagings.push_back(std::move(vn));
                state.reserve_gpu_shared(anchor.root_host, anchor.anchor_node->topo_index,
                                         anchor.root_host, halo_bytes);
            }
            continue;
        }

        if (anchor.num_read_sites != 1) {
            continue;
        }
        const std::vector<int64_t> brick_box =
            compute_exact_producer_box_extents(ctx.dag, enode, cnode, c_box);
        const uint64_t brick_bytes = compute_box_bytes(enode, brick_box);
        if (brick_bytes == 0 ||
            !state.can_fit_gpu_shared(anchor.root_host, anchor.anchor_node->topo_index,
                                      anchor.root_host, brick_bytes)) {
            continue;
        }
        uint64_t tile_evals = 1;
        for (int64_t ce : c_box) {
            tile_evals *= static_cast<uint64_t>((std::max)(int64_t{1}, ce));
        }
        const uint64_t brick_pts = (std::max)(uint64_t{1}, brick_bytes / (std::max)(1, enode.bytes_per_point));
        if (static_cast<double>(tile_evals) <
            ctx.gtune.gpu_shared_stage_min_reuse * static_cast<double>(brick_pts)) {
            continue;
        }
        StagingSpec vn = make_gpu_shared_wrap_spec(
            enode, anchor, {cnode.name}, brick_box, brick_bytes,
            tree.funcs[anchor.root_host], ctx);
        try_upgrade_to_gpu_shared_async(
            enode, *anchor.anchor_node, PlacementKind::ComputeRoot, brick_box,
            ctx.target, ctx.gpu_cfg, ctx.gtune, vn);
        espec.stagings.push_back(std::move(vn));
        state.reserve_gpu_shared(anchor.root_host, anchor.anchor_node->topo_index,
                                 anchor.root_host, brick_bytes);
    }
}

// Law 4 (Storage Layout & Ring Overlap Law — Co-Staged `.in()` Wrapper Sibling Fusion):
// Merge cooperative `GPUShared` / `GPUSharedAsync` copy loops (`B.in(cons).compute_with(A.in(cons), pxi)`)
// when two staged 2D+ operands attach to the same `(consumer, anchor_func, compute_at_var, bx, by)`,
// halving shared-memory / `cp.async.wait_group` synchronization barriers per reduction step.
void pair_cowrap_siblings(ScheduleTree &tree, const FuncGraphInfo &dag) {
    auto find_first_wrap_edge = [](FuncScheduleSpec &fs) -> StagingSpec * {
        for (StagingSpec &vn : fs.stagings) {
            if (vn.kind == StagingKind::WrapEdge) {
                return &vn;
            }
        }
        return nullptr;
    };
    std::unordered_set<int> paired_in_wrappers;
    for (size_t i = 0; i < tree.funcs.size(); ++i) {
        StagingSpec *sia = find_first_wrap_edge(tree.funcs[i]);
        if (!sia || !sia->compute_with_peer_func.empty() ||
            sia->consumer_funcs.size() != 1 ||
            paired_in_wrappers.count(static_cast<int>(i)) > 0 ||
            dag.nodes[i].root_bounds.size() < 2) {
            continue;
        }
        const std::string anc_a = sia->effective_anchor_func();
        for (size_t j = i + 1; j < tree.funcs.size(); ++j) {
            StagingSpec *sib = find_first_wrap_edge(tree.funcs[j]);
            if (!sib || !sib->compute_with_peer_func.empty() ||
                sib->consumer_funcs.size() != 1 ||
                paired_in_wrappers.count(static_cast<int>(j)) > 0 ||
                dag.nodes[j].root_bounds.size() != dag.nodes[i].root_bounds.size()) {
                continue;
            }
            const std::string anc_b = sib->effective_anchor_func();
            if (sia->consumer_funcs[0] == sib->consumer_funcs[0] &&
                anc_a == anc_b &&
                sia->compute_at_var == sib->compute_at_var &&
                sia->bx == sib->bx && sia->by == sib->by &&
                ((sia->vec_lanes >= 2) == (sib->vec_lanes >= 2)) &&
                !sia->stage_loads_in_registers && !sib->stage_loads_in_registers) {
                sib->compute_with_peer_func = dag.nodes[i].name;
                paired_in_wrappers.insert(static_cast<int>(i));
                paired_in_wrappers.insert(static_cast<int>(j));
                break;
            }
        }
    }
}

// Forward-topological pass for guarded CPU `.async()` double-buffering on leaf folded
// `StoreAtComputeAt` stages after all upstream placements in `sg` are finalized.
void mark_async_ring_producers(PlacementState &state,
                               ScheduleTree &tree,
                               const PlacementContext &ctx,
                               const Subgraph &sg) {
    if (!ctx.gtune.enable_cpu_async || !ctx.cpu_cfg.enable_async_ring ||
        !ctx.caps.supports_cpu_threads) {
        return;
    }
    for (int idx : sg.func_indices) {
        if (state.async_count >= ctx.gtune.max_async_producers_per_subgraph) {
            break;
        }
        const FuncNode &node = ctx.dag.nodes[idx];
        FuncScheduleSpec &spec = tree.funcs[idx];
        if (spec.placement != PlacementKind::StoreAtComputeAt ||
            !spec.fold_storage.has_value() ||
            spec.fold_storage->factor < 2 ||
            !spec.fold_storage->fold_forward ||
            is_extern_func(node) ||
            node.num_tuple_elements != 1 ||
            num_func_stages(node) != 1 ||
            total_node_work_ops(node) < static_cast<int64_t>(ctx.gtune.min_parallel_work_ops) * 4) {
            continue;
        }
        bool all_upstreams_safe = true;
        std::vector<int> p_stack = {idx};
        std::unordered_set<int> visited_up;
        while (!p_stack.empty() && all_upstreams_safe) {
            const int cur_u = p_stack.back();
            p_stack.pop_back();
            for (const std::string &up_name : ctx.dag.nodes[cur_u].producers) {
                const FuncNode *up_n = ctx.dag.find_node(up_name);
                if (!up_n || !visited_up.insert(up_n->topo_index).second) {
                    continue;
                }
                const FuncScheduleSpec &up_sp = tree.funcs[up_n->topo_index];
                if (up_sp.placement == PlacementKind::ComputeInline) {
                    p_stack.push_back(up_n->topo_index);
                } else if (up_sp.placement != PlacementKind::ComputeRoot) {
                    all_upstreams_safe = false;
                    break;
                }
            }
        }
        if (all_upstreams_safe) {
            spec.hoist_storage = false;
            spec.async_producer = true;
            ++state.async_count;
        }
    }
}

// Adds up to two `.prefetch()`s of large `ComputeRoot` producers along the innermost serial
// scanline loop of each CPU `ComputeRoot` stage in `sg`.
void attach_cpu_prefetches(const PlacementState &state,
                           ScheduleTree &tree,
                           const PlacementContext &ctx,
                           const Subgraph &sg) {
    if (!ctx.cpu_cfg.enable_prefetch || ctx.gtune.cpu_prefetch_offset <= 0) {
        return;
    }
    for (int idx : sg.func_indices) {
        const FuncNode &node = ctx.dag.nodes[idx];
        FuncScheduleSpec &spec = tree.funcs[idx];
        if (is_extern_func(node) || spec.placement != PlacementKind::ComputeRoot || spec.stages.empty()) {
            continue;
        }
        StageScheduleSpec &st0 = spec.stages[0];
        SimulatedStage sim = simulate_stage_loops(node, ctx.trace, st0);
        if (!sim.valid || sim.inner_to_outer.size() < 2) {
            continue;
        }
        std::string scan_var;
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (!sl.is_rvar && sl.annotation == LoopAnnotation::Serial && sl.total_extent_est >= 4) {
                scan_var = sl.var;
                break;
            }
        }
        if (scan_var.empty()) {
            continue;
        }
        for (const std::string &pname : node.producers) {
            if (st0.prefetches.size() >= 2) {
                break;
            }
            const FuncNode *pnode = ctx.dag.find_node(pname);
            if (!pnode || is_extern_func(*pnode) ||
                tree.funcs[pnode->topo_index].placement != PlacementKind::ComputeRoot ||
                static_cast<uint64_t>(pnode->estimated_root_bytes) < state.budgets.l1_budget) {
                continue;
            }
            st0.prefetches.push_back(PrefetchSpec{pnode->name, scan_var, scan_var, ctx.gtune.cpu_prefetch_offset});
        }
    }
}

namespace {

// Finds the innermost non-vectorized pure scanline loop (and total outer pure trip count) of a
// scalar scatter update stage on `node`. Returns empty string if no eligible scatter stage exists.
std::string find_scatter_scanline_anchor(const FuncNode &node,
                                         const FuncScheduleSpec &spec,
                                         const TraceReport *trace,
                                         int64_t &outer_pure_ext_out) {
    outer_pure_ext_out = 1;
    for (size_t si = 1; si < node.stages.size(); ++si) {
        if (!node.stages[si].has_scatter_store || node.stages[si].rvars.empty()) {
            continue;
        }
        const StageScheduleSpec *u_st = nullptr;
        for (const StageScheduleSpec &cand_st : spec.stages) {
            if (cand_st.stage_index == static_cast<int>(si)) {
                u_st = &cand_st;
                break;
            }
        }
        if (!u_st) {
            continue;
        }
        const SimulatedStage u_sim = simulate_stage_loops(node, trace, *u_st);
        if (!u_sim.valid) {
            continue;
        }
        const bool rvar_vectorized = std::any_of(
            u_sim.inner_to_outer.begin(), u_sim.inner_to_outer.end(),
            [](const SimulatedLoop &sl) {
                return sl.is_rvar && sl.annotation == LoopAnnotation::Vectorize;
            });
        if (rvar_vectorized) {
            continue;
        }
        std::string scan_var;
        for (const SimulatedLoop &sl : u_sim.inner_to_outer) {
            if (sl.is_rvar || sl.annotation == LoopAnnotation::Vectorize) {
                continue;
            }
            if (scan_var.empty()) {
                scan_var = sl.var;
            }
            outer_pure_ext_out = saturating_mul_i64(outer_pure_ext_out, (std::max)(int64_t{1}, sl.total_extent_est));
        }
        if (!scan_var.empty()) {
            return scan_var;
        }
    }
    return {};
}

}  // namespace

// Vectorized L1 scanline `SplitCone` (`p.clone_in(scatter_cons)`) for pure conversions
// (such as an RGB->luma conversion) shared with or inlined into a scalar scatter RVar stage,
// avoiding scalar per-bin recomputation while keeping downstream consumers fused/inlined.
void attach_scatter_scanline_cones(const PlacementState &state,
                                   ScheduleTree &tree,
                                   const PlacementContext &ctx,
                                   const Subgraph &sg) {
    for (int idx : sg.func_indices) {
        const FuncNode &node = ctx.dag.nodes[idx];
        const FuncScheduleSpec &spec = tree.funcs[idx];
        if (is_extern_func(node) || spec.placement != PlacementKind::ComputeRoot) {
            continue;
        }
        int64_t outer_pure_ext = 1;
        const std::string scan_var = find_scatter_scanline_anchor(node, spec, ctx.trace, outer_pure_ext);
        if (scan_var.empty()) {
            continue;
        }

        for (const std::string &pname : node.producers) {
            const FuncNode *pnode = ctx.dag.find_node(pname);
            if (!pnode || is_extern_func(*pnode) || !can_inline_func(*pnode) ||
                pnode->stages.size() != 1 || pnode->is_wrapper ||
                pnode->num_tuple_elements != 1 || pnode->producers.empty() ||
                pnode->root_bounds.empty()) {
                continue;
            }
            const int64_t p_ops = total_node_alu_ops(*pnode);
            if (p_ops < 3 || p_ops > ctx.gtune.max_inlined_ast_ops) {
                continue;
            }
            FuncScheduleSpec &espec = tree.funcs[pnode->topo_index];
            if (espec.has_lock(ScheduleLock::Placement) ||
                (pnode->consumers.size() < 2 && espec.placement != PlacementKind::ComputeInline)) {
                continue;
            }
            const bool already_staged = std::any_of(
                espec.stagings.begin(), espec.stagings.end(),
                [&](const StagingSpec &vn) {
                    return (vn.kind == StagingKind::SplitCone || vn.kind == StagingKind::WrapEdge) &&
                           (vn.effective_anchor_func() == node.name ||
                            std::find(vn.consumer_funcs.begin(), vn.consumer_funcs.end(),
                                      node.name) != vn.consumer_funcs.end());
                });
            if (already_staged) {
                continue;
            }
            const int nat_v = natural_vector_lanes(*pnode, ctx.hw);
            const int elem_bits = (std::max)(8, pnode->bytes_per_point * 8);
            const int wide_v = (std::max)(nat_v, (std::max)(128, ctx.hw.simd.vector_bits * 2) / elem_bits);
            if (pnode->root_bounds[0].extent_est < static_cast<int64_t>(nat_v) * 2) {
                continue;
            }
            const uint64_t est_scan_bytes = static_cast<uint64_t>(
                (std::max)(int64_t{1}, pnode->estimated_root_bytes) /
                (std::max)(int64_t{1}, outer_pure_ext));
            if (est_scan_bytes == 0 || est_scan_bytes > state.budgets.l1_budget / 2) {
                continue;
            }
            StagingSpec vn;
            vn.kind = StagingKind::SplitCone;
            vn.consumer_funcs.push_back(node.name);
            vn.anchor_func = node.name;
            vn.compute_at_var = scan_var;
            vn.memory_type = MemoryType::Stack;
            vn.vec_lanes = wide_v;
            vn.est_bytes = est_scan_bytes;
            espec.stagings.push_back(std::move(vn));
        }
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

// Spatially-pure multi-D scatter (`histogram(x, y, zi, c)`): privatizes an `x_tile x 1` tile of

// coalesced vectors once to DRAM.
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
