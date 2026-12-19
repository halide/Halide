#include "synthesis/StorageGPU.h"

#include "analysis/Dataflow.h"
#include "analysis/Fusion.h"
#include "hardware/Model.h"
#include "schedule/Simulation.h"
#include "synthesis/TensorTiler.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// True when `stage` binds `var` to `LoopAnnotation::Unroll`.
bool is_unrolled(const StageScheduleSpec &stage, const std::string &var) {
    for (const LoopBinding &lb : stage.bindings) {
        if (lb.var == var && lb.annotation == LoopAnnotation::Unroll) {
            return true;
        }
    }
    return false;
}

bool is_gpu_parallel_annotation(LoopAnnotation ann) {
    return ann == LoopAnnotation::GPUBlock ||
           ann == LoopAnnotation::GPUThread ||
           ann == LoopAnnotation::GPULane;
}

}  // namespace

// Extracts the effective `(bx, by)` `GPUThread`/`GPULane` extents actually emitted on `cspec`'s
// Stage 0 (accounting for small-grid occupancy shrinking in `apply_gpu_root_tiling`).
std::pair<int, int> extract_effective_gpu_threads(const FuncScheduleSpec &cspec,
                                                  const ScopeTilePlan &fallback_plan) {
    int eff_bx = (std::max)(2, fallback_plan.workgroup_x);
    int eff_by = (std::max)(2, fallback_plan.workgroup_y);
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
    // 3D+ tensors flatten all outer dimensions together with the vectorized dim0 strip across the
    // full `(host_bx, host_by)` threadgroup, so `out_bx` does not shrink to `panel_ext0 / vec`
    // and narrow dim0/dim1 panels (e.g. `1x1` conv weights `(co, 1, 1, ci)`) still utilize 100%
    // of block threads with coalesced vector loads.
    if (node.root_bounds.size() >= 3) {
        out_vec = compute_gpu_vector_load_lanes(node, target, hw, panel_ext0, 1);
        return;
    }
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
                                     const ScopeTilePlan &plan,
                                     const GrammarConfig &gtune,
                                     StagingSpec &ss,
                                     bool allow_scalar_downgrade) {
    const std::vector<AsyncCopySpec> async_units =
        HardwareCapabilities::async_copy_units_for(target, gtune.enable_gpu_shared_async);
    if (!plan.use_async_copy_engine || async_units.empty() ||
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

    // 3D+ cooperative wrappers split dim 0 only by `vec_lanes` before flattening all outer dims
    // across `(bx, by)`, so dim 0 only needs `vec_lanes` divisibility rather than `bx * vec_lanes`.
    const int dma_bx = (node.root_bounds.size() >= 3) ? 1 : ss.bx;
    if (dma.can_transfer_vector(elem_bytes, ss.vec_lanes, ext0, dma_bx, anchor_dim0_const)) {
        if (ss.align_modulus > 0 && (ss.align_modulus % ss.vec_lanes) != 0) {
            ss.align_modulus = ((ss.align_modulus + ss.vec_lanes - 1) / ss.vec_lanes) * ss.vec_lanes;
        }
        ss.memory_type = dma.memory_type;
        return;
    }

    if ((allow_scalar_downgrade || ss.vec_lanes <= 1) && dma.can_transfer_scalar(elem_bytes)) {
        ss.vec_lanes = 1;
        ss.memory_type = dma.memory_type;
    }
}

// Extracts per-thread consumer subtile extents and tracks which dimensions have compile-time
// constant upper bounds via `simulate_stage_loops` loop provenance (`SimulatedLoop::origin_dim_mask`
// and `GPUBlock`/`GPUThread`/`GPULane` annotations).
void compute_gpu_per_thread_consumer_box(const FuncNode &cnode,
                                         const FuncScheduleSpec &cspec,
                                         const std::vector<int64_t> &outer_box,
                                         const ScopeTilePlan &eff_plan,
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
            c_tbox_out[0] = (std::max)(1, eff_plan.micro_x);
            c_dim_const_out[0] = true;
        }
        if (c_tbox_out.size() >= 2) {
            c_tbox_out[1] = (std::max)(1, eff_plan.micro_y);
            c_dim_const_out[1] = true;
        }
        return;
    }

    const StageScheduleSpec &st0 = cspec.stages[0];
    const SimulatedStage sim = simulate_stage_loops(cnode, nullptr, st0);
    if (!sim.valid) {
        return;
    }

    const bool is_nested_reg =
        (cspec.placement == PlacementKind::ComputeAt &&
         cspec.memory_type == MemoryType::Register);

    for (size_t d = 0; d < cnode.root_bounds.size() && d < c_tbox_out.size(); ++d) {
        const std::string &vname = cnode.root_bounds[d].var;
        int64_t box_d = (std::max)(int64_t{1}, c_tbox_out[d]);
        bool box_d_const = c_dim_const_out[d];

        if (cspec.placement != PlacementKind::ComputeRoot) {
            for (const BoundExtentSpec &be : cspec.bound_extents) {
                if (be.dim_var == vname && be.extent >= 1) {
                    box_d = is_nested_reg ?
                                static_cast<int64_t>(be.extent) :
                                (std::min)(box_d, static_cast<int64_t>(be.extent));
                    box_d_const = true;
                    break;
                }
            }
        }

        if (d >= 32) {
            c_tbox_out[d] = box_d;
            c_dim_const_out[d] = box_d_const;
            continue;
        }
        const uint32_t bit = uint32_t{1} << d;

        bool saw_gpu_parallel = false;
        int64_t max_dim_step = 1;
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (sl.is_rvar || (sl.origin_dim_mask & bit) == 0u) {
                continue;
            }
            if (is_gpu_parallel_annotation(sl.annotation)) {
                saw_gpu_parallel = true;
            }
            max_dim_step = (std::max)(max_dim_step, (std::max)(int64_t{1}, sl.step_extent));
        }

        if (is_nested_reg && !saw_gpu_parallel) {
            // A thread-local `Register` consumer (`ComputeAt` inside a host `GPUThread`) has no
            // `GPUThread` loops of its own; if `bound_extents` omitted `vname`, recover its
            // constant unrolled subtile span directly from `sim`.
            if (!box_d_const) {
                for (const SimulatedLoop &sl : sim.inner_to_outer) {
                    if (!sl.is_rvar && sl.origin_dim_mask == bit &&
                        sl.annotation == LoopAnnotation::Unroll && sl.total_extent_est >= 1) {
                        box_d = saturating_mul_i64((std::max)(int64_t{1}, sl.step_extent),
                                                   sl.total_extent_est);
                        box_d_const = true;
                        break;
                    }
                }
            }
            c_tbox_out[d] = (std::max)(int64_t{1}, box_d);
            c_dim_const_out[d] = box_d_const || c_tbox_out[d] <= 1;
            continue;
        }

        if (!saw_gpu_parallel) {
            c_tbox_out[d] = (std::max)(int64_t{1}, box_d);
            c_dim_const_out[d] = box_d_const || c_tbox_out[d] <= 1;
            continue;
        }

        int64_t span_offset = 0;
        bool all_const = true;
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (sl.is_rvar || (sl.origin_dim_mask & bit) == 0u ||
                is_gpu_parallel_annotation(sl.annotation)) {
                continue;
            }
            const int64_t step = (std::max)(int64_t{1}, sl.step_extent);
            const bool is_outermost_on_dim = (step == max_dim_step);
            const int64_t trips =
                is_outermost_on_dim ?
                    ((box_d + step - 1) / step) :
                    (std::max)(int64_t{1}, sl.total_extent_est);
            const bool loop_const =
                is_outermost_on_dim ? (box_d_const || trips <= 1) : sl.constant_extent;
            all_const = all_const && loop_const;
            if (trips > 1) {
                const int64_t term = saturating_mul_i64_half_max(trips - 1, step);
                span_offset = (std::min)(std::numeric_limits<int64_t>::max() / 2, span_offset + term);
            }
        }
        c_tbox_out[d] = (std::max)(int64_t{1}, 1 + span_offset);
        c_dim_const_out[d] = all_const;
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
                                           const std::vector<bool> &c_dim_const,
                                           bool always_bound_dim0) {
    ss.bound_extents.clear();
    // Register storage needs a fixed size in every dim, so any dim whose per-thread consumer box
    // is constant gets its producer footprint as a bound.
    for (size_t d = 0; d < reg_box.size() && d < node.root_bounds.size(); ++d) {
        if ((always_bound_dim0 && d == 0) || node.root_bounds[d].is_constant ||
            (d < c_dim_const.size() && c_dim_const[d])) {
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
                                            const ScopeTilePlan &plan,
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
                    cnode, cspec, c_outer_box, plan, c_tbox, c_dim_const);
                std::map<std::string, int64_t> fixed_rv = {{sp.old_var, static_cast<int64_t>(sp.factor)}};
                const std::vector<int64_t> reg_box =
                    compute_exact_producer_box_extents(dag, node, cnode, c_tbox, &fixed_rv);
                const uint64_t reg_bytes = compute_box_bytes(node, reg_box);
                if (reg_box.empty() || reg_box[0] < sp.factor || reg_bytes == 0 ||
                    reg_bytes > static_cast<uint64_t>(gtune.gpu_thread_local_max_bytes)) {
                    return true;
                }
                populate_register_stage_bound_extents(
                    ss, node, reg_box, c_dim_const, /*always_bound_dim0=*/true);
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
                                               const ScopeTilePlan &plan,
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
    compute_gpu_per_thread_consumer_box(cnode, cspec, c_outer_box, plan, c_tbox, c_dim_const);
    // Propagate `c_tbox` backward across any inlined intermediate stages between `cnode` and `node`
    // so multi-hop stencils (e.g. `gray -> Ix/Iy -> Sxx/Syy -> output`) get their exact halo box.
    std::vector<int64_t> reg_box;
    if (cnode.topo_index > node.topo_index && node.topo_index >= 0 &&
        static_cast<size_t>(cnode.topo_index) < dag.nodes.size()) {
        std::vector<std::vector<int64_t>> box_of(dag.nodes.size());
        box_of[static_cast<size_t>(cnode.topo_index)] = c_tbox;
        for (int k = cnode.topo_index - 1; k >= node.topo_index; --k) {
            const FuncNode &kn = dag.nodes[static_cast<size_t>(k)];
            std::vector<int64_t> req;
            detail::for_each_direct_consumer_id(dag, kn, [&](FuncId cid) {
                const FuncNode *cn = dag.node_at(cid);
                if (!cn || cn->topo_index <= k || box_of[static_cast<size_t>(cn->topo_index)].empty()) {
                    return;
                }
                const std::vector<int64_t> c_req = compute_exact_producer_box_extents(
                    dag, kn, *cn, box_of[static_cast<size_t>(cn->topo_index)]);
                if (req.empty()) {
                    req = c_req;
                } else {
                    for (size_t d = 0; d < req.size() && d < c_req.size(); ++d) {
                        req[d] = (std::max)(req[d], c_req[d]);
                    }
                }
            });
            if (!req.empty()) {
                box_of[static_cast<size_t>(k)] = std::move(req);
            }
        }
        reg_box = std::move(box_of[static_cast<size_t>(node.topo_index)]);
    }
    if (reg_box.empty()) {
        reg_box = compute_exact_producer_box_extents(dag, node, cnode, c_tbox);
    }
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
        ss, node, reg_box, c_dim_const, /*always_bound_dim0=*/false);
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
                                       const ScopeTilePlan &plan,
                                       const GrammarConfig &gtune,
                                       StagingSpec &ss) {
    if (!gtune.enable_two_level_in_staging || ss.kind != StagingKind::WrapEdge ||
        node.num_tuple_elements != 1 || !ss.compute_with_peer_func.empty()) {
        return;
    }
    const bool is_gpu_sh =
        (ss.memory_type == MemoryType::GPUShared ||
         ss.memory_type == MemoryType::GPUSharedAsync ||
         ss.memory_type == MemoryType::Register);
    const RegisterStagingEdgeTraits traits = classify_register_staging_edge(dag, node, cnode);
    const std::string eff_anchor_fn = ss.effective_anchor_func();

    if (traits.rvar_indexes_dim0 &&
        try_attach_rvar_register_load_stage_in(
            dag, node, cnode, cspec, c_outer_box, plan, gtune, is_gpu_sh, eff_anchor_fn, ss)) {
        return;
    }
    const bool has_stencil =
        traits.has_2d_stencil_window ||
        (ss.memory_type == MemoryType::Register &&
         (max_outgoing_stencil_span(dag, node, 0) > 1 ||
          max_outgoing_stencil_span(dag, node, 1) > 1));
    if (is_gpu_sh && has_stencil) {
        try_attach_stencil_register_load_stage_in(
            dag, node, cnode, cspec, c_outer_box, plan, gtune, eff_anchor_fn, ss);
    }
}

StagingSpec synthesize_edge_staging_spec(const HardwareModel &hw_model,
                                         const Target &target,
                                         const TuningConfig &tuning,
                                         const FuncNode &pnode,
                                         PlacementKind prod_placement,
                                         const FuncNode &anchor_node,
                                         const FuncScheduleSpec &anchor_spec,
                                         std::vector<std::string> consumer_funcs,
                                         const std::string &at_var,
                                         const std::vector<int64_t> &pbox,
                                         uint64_t est_bytes,
                                         MemoryType mem_type,
                                         bool adapt_gpu_threads,
                                         int override_gpu_bx,
                                         int override_gpu_by) {
    const bool is_gpu = hw_model.hierarchy.has_simt_workgroups();
    StagingSpec wrap;
    wrap.kind = StagingKind::WrapEdge;
    wrap.consumer_funcs = std::move(consumer_funcs);
    wrap.anchor_func = anchor_node.name;
    wrap.compute_at_var = at_var;
    wrap.memory_type = mem_type;
    wrap.hoist_storage = false;
    wrap.vec_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, hw_model.raw_profile);
    if (is_gpu && adapt_gpu_threads) {
        ScopeTilePlan fb = ScopeTilePlan::for_hierarchy(hw_model.hierarchy);
        fb.workgroup_x = tuning.tactics.shared_merge_block_x;
        fb.workgroup_y = tuning.tactics.shared_merge_block_y;
        const auto [raw_hbx, raw_hby] = extract_effective_gpu_threads(anchor_spec, fb);
        const int hbx = (override_gpu_bx > 0) ? override_gpu_bx : raw_hbx;
        const int hby = (override_gpu_by > 0) ? override_gpu_by : raw_hby;
        const int64_t e0 = !pbox.empty() ? pbox[0] : 1;
        adapt_gpu_shared_in_threads(
            pnode, target, hw_model.raw_profile, e0, hbx, hby,
            wrap.bx, wrap.by, wrap.vec_lanes);
        const int raw_align = compute_coprime_stride_modulus(
            pnode, pbox, MemoryTierId::GPUShared, wrap.vec_lanes, hw_model, tuning.grammar);
        wrap.align_modulus =
            (wrap.vec_lanes >= 2 || (raw_align > 1 && (raw_align & (raw_align - 1)) == 0)) ?
                raw_align :
                0;
        if (tuning.grammar.enable_gpu_shared_async && !hw_model.caps.async_copy_units.empty()) {
            ScopeTilePlan ag = ScopeTilePlan::for_hierarchy(hw_model.hierarchy);
            ag.use_async_copy_engine = true;
            try_upgrade_to_gpu_shared_async(
                pnode, anchor_node, prod_placement, pbox, target, ag, tuning.grammar, wrap);
        }
    } else {
        wrap.bx = tuning.tactics.shared_merge_block_x;
        wrap.by = tuning.tactics.shared_merge_block_y;
    }
    wrap.est_bytes = est_bytes;
    return wrap;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
