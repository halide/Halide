#include "synthesis/Tiling.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "synthesis/CandidateConfig.h"
#include "synthesis/Reduction.h"
#include "synthesis/TensorTiler.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

struct CPUVectorDims {
    int vec_idx = 0;
    int sec_idx = -1;
    int v_lanes = 1;
    int reg_unroll_cap = 1;
    int cache_line_elems = 1;
    int64_t vec_safe_ext = 1;
    int64_t comp_vec_ext = 0;
};

// Tiles a `ComputeRoot` GPU pure stage into `GPUBlock`, `GPUThread`, and optional `GPULane` loops
// with register-bounded contiguous thread coarsening (`coarsen_x`/`coarsen_y`) and tiny-channel unrolling.
// Mutates `spec` (`never_partition_all`, `tile_x`, `tile_y`, `unroll_factor`), `st`, and `used_vars`.
void apply_gpu_root_tiling(FuncScheduleSpec &spec,
                           StageScheduleSpec &st,
                           const FuncNode &node,
                           const Target &target,
                           const StageDimsInfo &dims,
                           const HardwareProfile &hw,
                           const GPUCandidateConfig &gpu_cfg,
                           const GrammarConfig &gtune,
                           int max_threads,
                           int warp,
                           std::set<std::string> &used_vars) {
    // Prevent PartitionLoops from splitting clamped stencil GPU kernels into multiple launches.
    spec.never_partition_all = true;

    const int reg_unroll_cap = max_live_ssa_unroll(
        node, 0, hw, /*is_gpu=*/true, gtune.register_accum_utilization_cap);

    // Module 3 (`TensorTiler` 4-Tier Multi-Warp Reuse-Matrix Tiling on GPU):
    // Maps `preferred_reuse_lane_dim >= 0` (`extent >= 8`) plus spatial broadcast axes onto a
    // multi-warp CTA (`4-8` warps) with `(cx, cy)` per-thread register tiles.
    if (apply_gpu_multiwarp_tensor_tiling(
            spec, st, node, dims, /*is_root_stage=*/true, /*is_update_stage=*/false,
            nullptr, target, hw, gpu_cfg, gtune, used_vars)) {
        return;
    }

    int spatial0 = 0;
    int inner_unroll_idx = -1;
    int inner_serial_idx = -1;
    std::string unrolled_tiny_inner;
    std::string unrolled_tiny_outer;

    if (dims.pure_dims.size() >= 3) {
        const int max_c_unroll = (std::min)(gtune.specialize_max_const_extent > 0 ? gtune.specialize_max_const_extent : 4,
                                            reg_unroll_cap);
        // Allow small trailing channel unrolling (`c <= 4` on 3D RGB/RGBA outputs, or `c <= 2` on
        // 4D+ stages like bilateral grids/cost pyramids without unrolling 4D batch `b=4` axes) so
        // each GPU thread evaluates all pixel channels together instead of launching redundant grids.
        // Coarsening `(cx, cy)` is budgeted below against `reg_unroll_cap / c_ext`.
        const int64_t back_ext = dims.pure_dims.back().extent_est;
        const bool allow_back_c_ext =
            (dims.pure_dims.size() == 3) ? (back_ext >= 2 && back_ext <= max_c_unroll) :
                                           (back_ext >= 2 && back_ext <= 2);
        const bool specialized_back_c =
            (dims.pure_dims.size() >= 3 &&
             (node.is_output || dims.pure_dims[0].extent_est >= 16) &&
             gtune.specialize_max_const_extent > 0 &&
             allow_back_c_ext);
        if (dims.pure_dims[0].extent_est >= 2 &&
            dims.pure_dims[0].extent_est <= reg_unroll_cap &&
            dims.pure_dims[1].extent_est > dims.pure_dims[0].extent_est * 2) {
            inner_unroll_idx = 0;
            spatial0 = 1;
        } else if (((dims.pure_dims.back().is_constant || node.has_interleaved_output_stride || specialized_back_c) &&
                    back_ext >= 2 &&
                    back_ext <= reg_unroll_cap &&
                    (dims.pure_dims.size() == 3 || back_ext <= 2 || node.has_interleaved_output_stride) &&
                    (node.has_interleaved_output_stride || specialized_back_c || gpu_cfg.coarsen_x > 1))) {
            inner_unroll_idx = static_cast<int>(dims.pure_dims.size()) - 1;
            spatial0 = 0;
        } else if (dims.pure_dims.size() >= 4 &&
                   !node.producers.empty() &&
                   !node.is_output &&
                   num_func_stages(node) == 1 &&
                   dims.pure_dims.back().extent_est >= 2 &&
                   dims.pure_dims.back().extent_est <= gtune.small_rvar_unroll_product_cap) {
            // Keep bounded trailing channel axis inside GPUThread whenever the leading 3D spatial
            // volume exists so per-cell 3D producers evaluate once per thread rather than per channel block.
            inner_serial_idx = static_cast<int>(dims.pure_dims.size()) - 1;
        }
    }

    if (inner_unroll_idx >= 0) {
        int c_ext = static_cast<int>(dims.pure_dims[inner_unroll_idx].extent_est);
        std::tie(unrolled_tiny_outer, unrolled_tiny_inner) =
            split_and_unroll(st, dims.pure_dims[inner_unroll_idx].var, c_ext, "pg_co", "pg_ci", used_vars);
    }

    const int excluded_dims = (inner_unroll_idx >= 0 ? 1 : 0) + (inner_serial_idx >= 0 ? 1 : 0);
    const int remaining_pure = static_cast<int>(dims.pure_dims.size()) - excluded_dims;
    if (remaining_pure == 1) {
        const DimBound &dx = dims.pure_dims[spatial0];
        int threads_1d = clamp_int(gpu_cfg.bx * gpu_cfg.by, warp, (std::min)(max_threads, gtune.portable_gpu_max_workgroup));
        if (dx.extent_est > 0 && dx.extent_est < threads_1d) {
            threads_1d = (std::max)(1, next_power_of_two_int(dx.extent_est));
            threads_1d = (std::min)(threads_1d, max_threads);
        }
        if (threads_1d < 2) {
            threads_1d = 2;
        }
        const int cx_cap = (std::max)(1, reg_unroll_cap);
        const int cx = (gpu_cfg.coarsen_x > 1 && dx.extent_est >= threads_1d * gpu_cfg.coarsen_x * 2) ?
                           (std::min)(gpu_cfg.coarsen_x, cx_cap) :
                           1;

        std::string bx_var = make_unique_var("pg_bx", used_vars);
        std::string tx_var = make_unique_var("pg_tx", used_vars);
        if (cx > 1) {
            std::string tx_full = make_unique_var("pg_txf", used_vars);
            std::string txi_var = make_unique_var("pg_txi", used_vars);
            st.splits.push_back({dx.var, bx_var, tx_full, threads_1d * cx, TailStrategy::GuardWithIf, false});
            st.splits.push_back({tx_full, txi_var, tx_var, threads_1d, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({txi_var, LoopAnnotation::Unroll, false});
            if (!unrolled_tiny_inner.empty()) {
                st.reorder_vars.push_back(unrolled_tiny_inner);
            }
            st.reorder_vars.push_back(txi_var);
        } else {
            st.splits.push_back({dx.var, bx_var, tx_var, threads_1d, TailStrategy::GuardWithIf, false});
            if (!unrolled_tiny_inner.empty()) {
                st.reorder_vars.push_back(unrolled_tiny_inner);
            }
        }
        st.reorder_vars.push_back(tx_var);
        st.reorder_vars.push_back(bx_var);
        st.bindings.push_back({tx_var, LoopAnnotation::GPUThread, false});
        st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});

        spec.tile_x = threads_1d * cx;
        spec.tile_y = 1;
        spec.unroll_factor = cx;
        return;
    }

    const DimBound &dx = dims.pure_dims[spatial0];
    const DimBound &dy = dims.pure_dims[spatial0 + 1];

    int bx = clamp_int(gpu_cfg.bx, 2, max_threads);
    int by = clamp_int(gpu_cfg.by, 1, (std::max)(1, max_threads / bx));
    if (dx.extent_est > 0 && dx.extent_est < bx && dx.extent_est >= 2) {
        bx = next_power_of_two_int(dx.extent_est);
    }
    if (dy.extent_est > 0 && dy.extent_est < by && dy.extent_est >= 2) {
        by = next_power_of_two_int(dy.extent_est);
    }
    bx = (std::max)(2, bx);
    by = (std::max)(2, (std::min)(by, (std::max)(2, max_threads / bx)));
    while (bx * by > max_threads && by > 2) {
        by /= 2;
    }
    while (bx * by > max_threads && bx > 2) {
        bx /= 2;
    }

    const bool scatter_consumer_root = (node.cut_reason == CutReason::ScatterConsumerRoot);
    if (scatter_consumer_root) {
        // Host a spatially-pure scatter producer (e.g. `histogram`) in `GPUShared` once per `(x, y)` CTA
        // by capping the CTA to <= 64-128 threads without `(cx, cy)` dilation and keeping outer `z` serial.
        while (bx * by > 128 && by > 2) {
            by /= 2;
        }
        while (bx * by > 128 && bx > 2) {
            bx /= 2;
        }
    }

    const bool is_contraction_epilogue =
        (gpu_cfg.rdom_strategy == RDomStrategy::RegisterAccum &&
         node.preferred_reuse_lane_dim >= 0 &&
         !node.producers.empty());
    const int gpu_acc_cap = clamp_int(
        static_cast<int>(std::floor(0.75 *
                                    (hw.gpu.max_registers_per_thread > 0 ?
                                         (std::min)(96, hw.gpu.max_registers_per_thread) :
                                         64))),
        4, 64);
    const int base_coarsen_cap = is_contraction_epilogue ? gpu_acc_cap : reg_unroll_cap;
    const int c_unroll = (inner_unroll_idx >= 0) ?
                             static_cast<int>((std::max)(int64_t{1}, dims.pure_dims[inner_unroll_idx].extent_est)) :
                             1;
    const int capped_base = (c_unroll >= 4) ? (std::min)(8, base_coarsen_cap) : base_coarsen_cap;
    const int eff_coarsen_cap = (std::max)(1, capped_base / c_unroll);
    const int cx_max = is_contraction_epilogue ? eff_coarsen_cap : (std::min)(4, eff_coarsen_cap);
    const int cx = (!scatter_consumer_root && gpu_cfg.coarsen_x > 1 && dx.extent_est >= bx * gpu_cfg.coarsen_x * 2) ?
                       (std::min)(gpu_cfg.coarsen_x, cx_max) :
                       1;
    const int cy = (!scatter_consumer_root && gpu_cfg.coarsen_y > 1 && dy.extent_est >= by * gpu_cfg.coarsen_y * 2) ?
                       (std::min)(gpu_cfg.coarsen_y, (std::max)(1, eff_coarsen_cap / cx)) :
                       1;

    int64_t extra_block_est = 1;
    for (size_t i = static_cast<size_t>(spatial0 + 2); i < dims.pure_dims.size(); ++i) {
        if (static_cast<int>(i) == inner_unroll_idx || static_cast<int>(i) == inner_serial_idx) {
            continue;
        }
        extra_block_est = (std::min)(int64_t{1} << 24,
                                     extra_block_est * (std::max)(int64_t{1}, dims.pure_dims[i].extent_est));
    }
    const int64_t min_sm_blocks = static_cast<int64_t>(
        std::ceil(gtune.gpu_min_blocks_per_sm * (std::max)(1, hw.gpu.compute_units)));
    auto est_total_blocks = [&]() -> int64_t {
        const int64_t bkx = (dx.extent_est + bx * cx - 1) / (std::max)(1, bx * cx);
        const int64_t bky = (dy.extent_est + by * cy - 1) / (std::max)(1, by * cy);
        return bkx * bky * extra_block_est;
    };
    while (est_total_blocks() < min_sm_blocks && bx * by > warp) {
        if (by >= 4 && bx * (by / 2) >= warp) {
            by /= 2;
        } else if (bx >= 4 && (bx / 2) * by >= warp) {
            bx /= 2;
        } else {
            break;
        }
    }

    std::string bx_var = make_unique_var("pg_bx", used_vars);
    std::string tx_var = make_unique_var("pg_tx", used_vars);
    std::string by_var = make_unique_var("pg_by", used_vars);
    std::string ty_var = make_unique_var("pg_ty", used_vars);
    const bool can_vec_gpu_store =
        ((cx == 2 || cx == 4) &&
         ((!is_contraction_epilogue && cy == 1 && gpu_cfg.lattice_level == DominanceLatticeLevel::AllRoot) ||
          (is_contraction_epilogue && node.is_output && dx.is_constant)) &&
         spatial0 == 0 && inner_unroll_idx < 0 && inner_serial_idx < 0 &&
         node.stages.size() == 1 && !node.has_interleaved_output_stride &&
         widest_output_type(node).bits() == 32 &&
         (dx.extent_est % (bx * cx)) == 0);
    const std::string txi_var = split_coarsened_thread_axis(
        st, dx.var, bx_var, tx_var, bx, cx, "pg_txf", "pg_txi", used_vars,
        can_vec_gpu_store ? LoopAnnotation::Vectorize : LoopAnnotation::Unroll);
    const std::string tyi_var = split_coarsened_thread_axis(
        st, dy.var, by_var, ty_var, by, cy, "pg_tyf", "pg_tyi", used_vars);

    if (!unrolled_tiny_inner.empty()) {
        st.reorder_vars.push_back(unrolled_tiny_inner);
    }
    if (inner_serial_idx >= 0) {
        st.reorder_vars.push_back(dims.pure_dims[inner_serial_idx].var);
    }
    if (!txi_var.empty()) {
        st.reorder_vars.push_back(txi_var);
    }
    if (!tyi_var.empty()) {
        st.reorder_vars.push_back(tyi_var);
    }

    std::vector<std::string> extra_outer;
    if (!unrolled_tiny_outer.empty()) {
        extra_outer.push_back(unrolled_tiny_outer);
    }
    for (size_t i = static_cast<size_t>(spatial0 + 2); i < dims.pure_dims.size(); ++i) {
        if (static_cast<int>(i) == inner_unroll_idx || static_cast<int>(i) == inner_serial_idx) {
            continue;
        }
        extra_outer.push_back(dims.pure_dims[i].var);
    }

    st.reorder_vars.push_back(tx_var);
    st.reorder_vars.push_back(ty_var);
    if (scatter_consumer_root) {
        // Keep higher dims (`z`) inside `(bx_var, by_var)` so a `ComputeAt(..., bx_var)` scatter
        // producer (`histogram`) executes once per `(x, y)` CTA inside `GPUShared`.
        for (const std::string &ev : extra_outer) {
            st.reorder_vars.push_back(ev);
        }
        st.reorder_vars.push_back(bx_var);
        st.reorder_vars.push_back(by_var);
    } else {
        st.reorder_vars.push_back(bx_var);
        st.reorder_vars.push_back(by_var);
        for (const std::string &ev : extra_outer) {
            st.reorder_vars.push_back(ev);
        }
    }

    const LoopAnnotation tx_ann =
        (gpu_cfg.use_gpu_lanes && bx == warp && HardwareCapabilities::gpu_lanes_supported(target, hw)) ?
            LoopAnnotation::GPULane :
            LoopAnnotation::GPUThread;
    st.bindings.push_back({tx_var, tx_ann, false});
    st.bindings.push_back({ty_var, LoopAnnotation::GPUThread, false});
    st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
    st.bindings.push_back({by_var, LoopAnnotation::GPUBlock, false});

    if (!scatter_consumer_root) {
        bind_extra_block_dims(st, extra_outer, used_vars);
    }

    spec.tile_x = bx * cx;
    spec.tile_y = by * cy;
    spec.unroll_factor = cx * cy;
}

// Cooperatively tiles a `GPUShared` producer stage across bounded `GPUThread` loops so
// `blockDim` stays within hardware workgroup limits while halo excess loops remain serial inside.
// Mutates `spec` (`tile_x`, `tile_y`, `unroll_factor`), `st`, and `used_vars`.
void apply_gpu_shared_tiling(FuncScheduleSpec &spec,
                             StageScheduleSpec &st,
                             const StageDimsInfo &dims,
                             const GPUCandidateConfig &gpu_cfg,
                             int max_threads,
                             std::set<std::string> &used_vars) {
    int bx = clamp_int(gpu_cfg.bx, 2, max_threads);
    int by = clamp_int(gpu_cfg.by, 2, (std::max)(2, max_threads / bx));
    while (bx * by > max_threads && by > 2) {
        by /= 2;
    }

    if (dims.pure_dims.size() == 1) {
        // Bound `thread_id_x` by `bx` (never `bx * by`) so a 1D `GPUShared` producer inside a 2D
        // `(bx, by)` CTA never inflates `(max_tid_x * max_tid_y)` past `max_threads_per_threadgroup`.
        const int b1 = clamp_int(bx, 2, (std::min)(max_threads, 256));
        std::string pxo = make_unique_var("pg_pxo", used_vars);
        std::string pxi = make_unique_var("pg_pxi", used_vars);
        st.splits.push_back({dims.pure_dims[0].var, pxo, pxi, b1, TailStrategy::GuardWithIf, false});
        st.reorder_vars = {pxo, pxi};
        st.bindings.push_back({pxi, LoopAnnotation::GPUThread, false});
        spec.tile_x = b1;
        spec.tile_y = 1;
        spec.unroll_factor = 1;
        return;
    }

    const int spatial0 = (dims.pure_dims.size() >= 3 && dims.pure_dims[0].extent_est <= 4) ? 1 : 0;
    std::string pxo = make_unique_var("pg_pxo", used_vars);
    std::string pxi = make_unique_var("pg_pxi", used_vars);
    std::string pyo = make_unique_var("pg_pyo", used_vars);
    std::string pyi = make_unique_var("pg_pyi", used_vars);
    st.splits.push_back({dims.pure_dims[spatial0].var, pxo, pxi, bx, TailStrategy::GuardWithIf, false});
    st.splits.push_back({dims.pure_dims[spatial0 + 1].var, pyo, pyi, by, TailStrategy::GuardWithIf, false});

    // Serial per-thread halo loops sit inside `GPUThread` loops.
    for (size_t i = 0; i < dims.pure_dims.size(); ++i) {
        if (static_cast<int>(i) != spatial0 && static_cast<int>(i) != spatial0 + 1) {
            st.reorder_vars.push_back(dims.pure_dims[i].var);
        }
    }
    st.reorder_vars.push_back(pxo);
    st.reorder_vars.push_back(pyo);
    st.reorder_vars.push_back(pxi);
    st.reorder_vars.push_back(pyi);

    st.bindings.push_back({pxi, LoopAnnotation::GPUThread, false});
    st.bindings.push_back({pyi, LoopAnnotation::GPUThread, false});
    spec.tile_x = bx;
    spec.tile_y = by;
    spec.unroll_factor = 1;
}

// Invariant 2 (`MemoryType::Register` Block-Level Promotion) — Pure Stage 0 Subtile Mapper.
// Approach: Schedules Stage 0 of a block-scoped (`GPUBlock` `ComputeAt`) `MemoryType::Register`
//   producer so each thread `(px, py)` initializes its exact contiguous `(cx, cy)` register subtile
//   `[__thread_id_x * cx .. __thread_id_x * cx + cx - 1]`.
// Key Points:
//   - Matches the consumer's `GPUThread` + `Unroll` coordinate intervals 1-to-1 so Halide's
//     `CheckGPUCrossTalk` and `PromoteGPURegisters` prove thread-private ownership and rewrite
//     the block-level allocation into per-thread hardware registers.
//   - Inputs: `dims`, `compute_box_extents`, `gpu_cfg`, `target`, `hw`.
//   - Side effects: mutates `spec`, `st`, and `used_vars`.
void apply_gpu_block_register_tiling(FuncScheduleSpec &spec,
                                     StageScheduleSpec &st,
                                     const FuncNode &node,
                                     const StageDimsInfo &dims,
                                     const std::vector<int64_t> *compute_box_extents,
                                     const GPUCandidateConfig &gpu_cfg,
                                     const GrammarConfig &gtune,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     int warp,
                                     std::set<std::string> &used_vars) {
    if (dims.pure_dims.size() < 2) {
        return;
    }

    // Module 3 (`TensorTiler` Block-Register Multi-Warp Initialization):
    if (compute_box_extents != nullptr &&
        apply_gpu_multiwarp_tensor_tiling(
            spec, st, node, dims, /*is_root_stage=*/false, /*is_update_stage=*/false,
            compute_box_extents, target, hw, gpu_cfg, gtune, used_vars)) {
        return;
    }

    const int64_t box_x = (compute_box_extents && !compute_box_extents->empty()) ?
                              (*compute_box_extents)[0] :
                              (gpu_cfg.bx * (std::max)(1, gpu_cfg.coarsen_x));
    const int64_t box_y = (compute_box_extents && compute_box_extents->size() >= 2) ?
                              (*compute_box_extents)[1] :
                              (gpu_cfg.by * (std::max)(1, gpu_cfg.coarsen_y));
    const int bx = (std::max)(2, gpu_cfg.bx);
    const int by = (std::max)(2, gpu_cfg.by);
    const int cx = static_cast<int>((std::max)(int64_t{1}, box_x / bx));
    const int cy = static_cast<int>((std::max)(int64_t{1}, box_y / by));

    std::string px_var = dims.pure_dims[0].var;
    std::string py_var = dims.pure_dims[1].var;
    std::string pxi_var;
    std::string pyi_var;
    if (cx > 1) {
        std::tie(px_var, pxi_var) = split_and_unroll(st, dims.pure_dims[0].var, cx, "pg_px", "pg_pxi", used_vars);
    }
    if (cy > 1) {
        std::tie(py_var, pyi_var) = split_and_unroll(st, dims.pure_dims[1].var, cy, "pg_py", "pg_pyi", used_vars);
    }

    if (!pxi_var.empty()) {
        st.reorder_vars.push_back(pxi_var);
    }
    if (!pyi_var.empty()) {
        st.reorder_vars.push_back(pyi_var);
    }
    for (size_t d = 2; d < dims.pure_dims.size(); ++d) {
        const int64_t d_ext = (compute_box_extents && d < compute_box_extents->size()) ?
                                  (*compute_box_extents)[d] :
                                  dims.pure_dims[d].extent_est;
        if (d_ext >= 2 && d_ext <= 8) {
            const auto [uo, ui] = split_and_unroll(st, dims.pure_dims[d].var, static_cast<int>(d_ext), "pg_uo", "pg_ui", used_vars);
            st.reorder_vars.push_back(ui);
            st.reorder_vars.push_back(uo);
        } else {
            st.reorder_vars.push_back(dims.pure_dims[d].var);
        }
    }
    st.reorder_vars.push_back(px_var);
    st.reorder_vars.push_back(py_var);

    const LoopAnnotation px_ann =
        (gpu_cfg.use_gpu_lanes && bx == warp && HardwareCapabilities::gpu_lanes_supported(target, hw)) ?
            LoopAnnotation::GPULane :
            LoopAnnotation::GPUThread;
    st.bindings.push_back({px_var, px_ann, false});
    st.bindings.push_back({py_var, LoopAnnotation::GPUThread, false});
    spec.tile_x = static_cast<int>(box_x);
    spec.tile_y = static_cast<int>(box_y);
    spec.unroll_factor = cx * cy;
}

// Invariant 3 (Pure Byte-Capacity Register Residency) — Thread-Local Unroller.
// Approach: Unrolls all bounded per-thread pure dimensions (`2 <= box_ext <= cap`) of a producer
//   computed inside `GPUThread` so every coordinate offset is a compile-time constant, allowing
//   `MemoryType::Register` promotion without off-chip local-memory spills.
// Key Points:
//   - Driven strictly by `compute_box_extents` and `gtune.small_rvar_unroll_product_cap` rather
//     than restricting to dimension 0 or single-stage functions.
//   - Mutates `spec`, `st`, and `used_vars`.
void apply_gpu_thread_local_tiling(FuncScheduleSpec &spec,
                                   StageScheduleSpec &st,
                                   const StageDimsInfo &dims,
                                   const std::vector<int64_t> *compute_box_extents,
                                   const GrammarConfig &gtune,
                                   std::set<std::string> &used_vars) {
    spec.tile_x = 1;
    spec.tile_y = 1;
    int prod = 1;
    const int cap = (std::max)(4, gtune.small_rvar_unroll_product_cap);
    for (size_t d = 0; d < dims.pure_dims.size(); ++d) {
        const int64_t ext = (compute_box_extents && d < compute_box_extents->size()) ?
                                (*compute_box_extents)[d] :
                                dims.pure_dims[d].extent_est;
        if (ext >= 2 && ext <= cap && prod * ext <= cap) {
            const int f = static_cast<int>(ext);
            split_and_unroll(st, dims.pure_dims[d].var, f, "pg_uo", "pg_ui", used_vars);
            prod *= f;
        }
    }
    spec.unroll_factor = prod;
}

// Invariant 5 (Semantics-Preserving `.specialize()` Fast Paths) — Symbolic Axis Specializer.
// Approach: Inspects an output `Func`'s `root_bounds` for small runtime-symbolic dimensions
//   (`!is_constant && extent_est <= specialize_max_const_extent`) observed in Phase 1 estimates/traces
//   and records chained single-equality `.specialize(min == M).specialize(extent == E)` specs.
// Key Points:
//   - Triggers Halide's `SimplifySpecializations` exact constant substitution on the hot path
//     (eliminating `GuardWithIf` scalar tail predicates and constant-folding channel `mux`es)
//     while keeping the un-specialized `else` branch intact for arbitrary runtime inputs.
//   - Skips functions using `compute_with` (which Halide forbids combining with `.specialize()`).
void populate_output_specializations(FuncScheduleSpec &spec,
                                     const FuncNode &node,
                                     const GrammarConfig &gtune) {
    spec.specializations.clear();
    if (!node.is_output || is_extern_func(node) || !spec.compute_with_func.empty() ||
        gtune.specialize_max_const_extent <= 0) {
        return;
    }
    for (size_t d = 0; d < node.root_bounds.size(); ++d) {
        const DimBound &db = node.root_bounds[d];
        if (!db.is_constant && db.extent_est >= 1 &&
            db.extent_est <= gtune.specialize_max_const_extent) {
            spec.specializations.push_back(DimSpecializationSpec{
                static_cast<int>(d), db.min_est, db.extent_est, 0});
            if (spec.specializations.size() >= 2) {
                break;
            }
        }
    }
}

// Selects the primary SIMD stride-1 axis (`vec_idx`), optional bounded secondary axis (`sec_idx`),
// effective vector lane count (`v_lanes`), and register/cache-line parameters for CPU pure stages.
// Pure function with no side effects.
CPUVectorDims select_cpu_vector_and_secondary_dims(const FuncScheduleSpec &spec,
                                                   const FuncNode &node,
                                                   const StageDimsInfo &dims,
                                                   const TraceReport *trace,
                                                   const HardwareProfile &hw,
                                                   const CPUCandidateConfig &cpu_cfg,
                                                   const GrammarConfig &gtune,
                                                   const std::vector<int64_t> *compute_box_extents) {
    CPUVectorDims sel;
    const int natural_v = natural_vector_lanes(node, hw);
    const StageAnalysis *sa0 = find_stage_analysis(node, 0);
    const FuncTraceSummary *ts = find_trace_summary(trace, node.name);
    sel.reg_unroll_cap = max_live_ssa_unroll(node, 0, hw, /*is_gpu=*/false);
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const int cl_bytes = hw.cache_hierarchy.cache_line_bytes > 0 ? hw.cache_hierarchy.cache_line_bytes : 64;
    sel.cache_line_elems = (std::max)(natural_v, cl_bytes / elem_bytes);

    int vec_idx = (sa0 && sa0->preferred_stride1_dim >= 0 &&
                   sa0->preferred_stride1_dim < static_cast<int>(dims.pure_dims.size())) ?
                      sa0->preferred_stride1_dim :
                      0;
    if (cpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis && !node.is_output &&
        node.preferred_reuse_lane_dim >= 0 &&
        node.preferred_reuse_lane_dim < static_cast<int>(dims.pure_dims.size()) &&
        dims.pure_dims[node.preferred_reuse_lane_dim].extent_est >= natural_v) {
        vec_idx = node.preferred_reuse_lane_dim;
    }
    if (dims.pure_dims[vec_idx].extent_est < natural_v) {
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (dims.pure_dims[i].extent_est >= natural_v) {
                vec_idx = i;
                break;
            }
        }
    }
    if (ts && ts->inner_load_stride_abs > 1 && vec_idx == 0 && dims.pure_dims.size() >= 2 &&
        !(sa0 && sa0->has_transposed_access) &&
        dims.pure_dims[1].extent_est >= natural_v &&
        dims.pure_dims[0].extent_est < natural_v) {
        vec_idx = 1;
    }
    sel.vec_idx = vec_idx;

    if (dims.pure_dims.size() >= 3) {
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            const bool is_trailing_small_chan =
                (i == static_cast<int>(dims.pure_dims.size()) - 1 && !node.producers.empty() &&
                 cpu_cfg.inner_permute_non_stride1);
            if (i != vec_idx && dims.pure_dims[i].extent_est >= 2 &&
                dims.pure_dims[i].extent_est <= (std::max)(4, sel.reg_unroll_cap * 2) &&
                (dims.pure_dims[i].extent_est * 4 <= dims.pure_dims[vec_idx].extent_est ||
                 is_trailing_small_chan)) {
                sel.sec_idx = i;
                break;
            }
        }
    }

    const DimBound &vec_dim = dims.pure_dims[vec_idx];
    sel.vec_safe_ext = min_safe_extent_for_dim(node, trace, vec_dim);
    sel.comp_vec_ext = (compute_box_extents != nullptr &&
                        static_cast<size_t>(vec_idx) < compute_box_extents->size()) ?
                           (*compute_box_extents)[vec_idx] :
                           (spec.placement == PlacementKind::ComputeRoot ? vec_dim.extent_est : int64_t{0});
    const int narrow_mult =
        (gtune.enable_narrow_simd_widening && node.min_ast_elem_bytes >= 1 &&
         node.min_ast_elem_bytes < elem_bytes) ?
            clamp_int(elem_bytes / node.min_ast_elem_bytes, 1, (std::min)(4, sel.reg_unroll_cap)) :
            1;
    const int mult = clamp_int((std::max)(cpu_cfg.vec_width_mult, narrow_mult), 1, gtune.max_vector_multiple);
    const int requested_v = ((spec.placement == PlacementKind::ComputeRoot &&
                              vec_dim.extent_est >= static_cast<int64_t>(natural_v) * mult * 2) ||
                             (sel.comp_vec_ext >= static_cast<int64_t>(natural_v) * mult * 2 &&
                              sel.vec_safe_ext >= static_cast<int64_t>(natural_v) * mult * 2)) ?
                                (natural_v * mult) :
                                natural_v;
    sel.v_lanes = effective_vector_lanes(requested_v, vec_dim.extent_est);
    return sel;
}

// Picks the CPU tile row dimension: the first pure dim that is neither the SIMD dim nor the
// secondary (channel) dim, else the first non-SIMD dim (-1 for 1D stages).
int select_cpu_tile_y_dim(const StageDimsInfo &dims, const CPUVectorDims &sel) {
    int y_idx = -1;
    for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
        if (i != sel.vec_idx && i != sel.sec_idx) {
            y_idx = i;
            break;
        }
    }
    if (y_idx < 0) {
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (i != sel.vec_idx) {
                y_idx = i;
                break;
            }
        }
    }
    return y_idx;
}

// Requested rows per CPU tile along `y_idx`: `cpu_cfg.tile_y`, widened to absorb a small boundary
// sliver on large internal tiles and narrowed when too few outer tasks would remain to balance
// work across cores.
int choose_cpu_tile_rows(const FuncNode &node,
                         const StageDimsInfo &dims,
                         const CPUVectorDims &sel,
                         int y_idx,
                         int tx_outer_used,
                         bool want_transpose_l1,
                         bool do_inner_sec,
                         const HardwareProfile &hw,
                         const CPUCandidateConfig &cpu_cfg,
                         const GrammarConfig &gtune) {
    const DimBound &dy = dims.pure_dims[y_idx];
    const DimBound &vec_dim = dims.pure_dims[sel.vec_idx];
    int req_ty = (std::max)(1, cpu_cfg.tile_y);
    if (!node.is_output && req_ty >= 128 && dy.extent_est > req_ty * 2) {
        const int64_t ny_fit = dy.extent_est / req_ty;
        const int64_t rem_y = dy.extent_est - ny_fit * req_ty;
        if (ny_fit >= 2 && rem_y > 0 && rem_y * 4 <= ny_fit * req_ty) {
            req_ty = static_cast<int>((dy.extent_est + ny_fit - 1) / ny_fit);
        }
    }
    // Ensure enough outer parallel tasks for work-stealing and multi-CCD L3 balance whenever
    // splitting `dy` finer leaves >= `min_parallel_work_ops` per task; preserve exact 1-wave
    // 2D sliding-window grids (`cur_tasks == eff_threads`) so warm-up recompute does not double.
    const int eff_threads_y = (std::max)(1, hw.core_topology.effective_threads());
    const int64_t x_tile_trips = (tx_outer_used > 0) ?
                                     ((vec_dim.extent_est + tx_outer_used - 1) / tx_outer_used) :
                                     int64_t{1};
    if (req_ty >= 16 && eff_threads_y >= 4 && cpu_cfg.unroll_y <= 1 && !want_transpose_l1 &&
        dims.pure_dims[y_idx].extent_est > req_ty) {
        int64_t outer_extra_trips = x_tile_trips;
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (i == sel.vec_idx || i == y_idx || (do_inner_sec && i == sel.sec_idx)) {
                continue;
            }
            outer_extra_trips = (std::min)(int64_t{1} << 20,
                                           outer_extra_trips * (std::max)(int64_t{1}, dims.pure_dims[i].extent_est));
        }
        const int64_t cur_tasks = ((dy.extent_est + req_ty - 1) / req_ty) * outer_extra_trips;
        const bool exact_2d_wave =
            (cpu_cfg.lattice_level == DominanceLatticeLevel::SlidingRing ||
             !hw.core_topology.heterogeneous_perf_cores) &&
            (tx_outer_used > 0 && cur_tasks >= eff_threads_y && (cur_tasks % eff_threads_y) == 0);
        const int64_t slack_mult = hw.core_topology.heterogeneous_perf_cores ? int64_t{4} : int64_t{2};
        const int64_t target_tasks = exact_2d_wave ?
                                         static_cast<int64_t>(eff_threads_y) :
                                         static_cast<int64_t>(eff_threads_y) * slack_mult;
        if (cur_tasks < target_tasks &&
            total_node_work_ops(node) >= target_tasks * gtune.min_parallel_work_ops) {
            const int64_t min_ty_floor = hw.core_topology.heterogeneous_perf_cores ? int64_t{8} : int64_t{16};
            const int64_t max_ty_for_slack =
                (std::max)(min_ty_floor,
                           (dy.extent_est * outer_extra_trips) / (std::max)(int64_t{1}, target_tasks));
            req_ty = (std::min)(req_ty, static_cast<int>(max_ty_for_slack));
        }
    }
    return req_ty;
}

// Estimated ALU + memory ops of one evaluation of stage `stage_index` over its pure domain
// (saturating at 2^40).
int64_t estimate_stage_work_ops(const FuncNode &node, const StageDimsInfo &dims, int stage_index) {
    int64_t stage0_pts = 1;
    for (const DimBound &db : dims.pure_dims) {
        stage0_pts = (std::min)(int64_t{1} << 40, stage0_pts * (std::max)(int64_t{1}, db.extent_est));
    }
    const StageAnalysis *sa_st0 = find_stage_analysis(node, stage_index);
    const int64_t stage0_ops_per_pt =
        sa_st0 ? (std::max)(int64_t{1}, sa_st0->ops.total_alu_ops() + sa_st0->ops.loads + sa_st0->ops.stores) :
                 int64_t{1};
    return (stage0_pts > (int64_t{1} << 40) / stage0_ops_per_pt) ? (int64_t{1} << 40) : (stage0_pts * stage0_ops_per_pt);
}

// Applies 1D strip, 2D L2 tile, or L1 cache-line transpose blocking, inner channel permutation,
// and outer task parallelization to a `ComputeRoot` CPU pure stage.
// Mutates `spec` (`tile_x`, `tile_y`, `unroll_factor`), `st`, and `used_vars`.
void apply_cpu_root_tiling(FuncScheduleSpec &spec,
                           StageScheduleSpec &st,
                           const FuncNode &node,
                           const StageDimsInfo &dims,
                           const CPUVectorDims &sel,
                           const Target &target,
                           const HardwareProfile &hw,
                           const CPUCandidateConfig &cpu_cfg,
                           const GrammarConfig &gtune,
                           std::set<std::string> &used_vars) {
    const int y_idx = select_cpu_tile_y_dim(dims, sel);

    const StageAnalysis *sa0 = find_stage_analysis(node, 0);
    const DimBound &vec_dim = dims.pure_dims[sel.vec_idx];
    const bool want_transpose_l1 = (cpu_cfg.transpose_tile_l1 || (sa0 && sa0->has_transposed_access)) &&
                                   y_idx >= 0 && sel.v_lanes >= 2;
    const int acc_reg_cap = cpu_acc_reg_cap(hw, gtune);
    const int eff_unroll_cap = (cpu_cfg.lattice_level == DominanceLatticeLevel::InnerSubtileComputeAt &&
                                !node.producers.empty()) ?
                                   acc_reg_cap :
                                   sel.reg_unroll_cap;
    const int64_t req_vec_span = static_cast<int64_t>(sel.v_lanes) * cpu_cfg.unroll_x;
    const bool exact_or_double_vec_span =
        (vec_dim.extent_est >= req_vec_span * 2) ||
        (vec_dim.extent_est >= req_vec_span && (vec_dim.extent_est % req_vec_span) == 0);
    const int ux = (!want_transpose_l1 && cpu_cfg.unroll_x > 1 && sel.v_lanes >= 2 &&
                    exact_or_double_vec_span) ?
                       (std::min)(cpu_cfg.unroll_x, eff_unroll_cap) :
                       1;

    const int qx = (sel.vec_idx == 0) ? (std::max)(1, node.align_quantum_x) : 1;
    const int qy = (y_idx == 1) ? (std::max)(1, node.align_quantum_y) : 1;

    std::string xo_var;
    std::string xi_var;
    std::string xoi_var;
    int tx_outer_used = 0;

    if (sel.v_lanes >= 2) {
        xo_var = make_unique_var(kVecTileOuterPrefix, used_vars);
        xi_var = make_unique_var("pg_xi", used_vars);
        if (want_transpose_l1 && vec_dim.extent_est >= sel.cache_line_elems * 2) {
            // 2D L1 cache-line block keeps crossed producer/consumer stride-1 axes L1-resident.
            int tx_blk = (std::max)(sel.v_lanes, sel.cache_line_elems);
            if (qx > 1) {
                tx_blk = ((tx_blk + qx - 1) / qx) * qx;
            }
            if (tx_blk > sel.v_lanes && vec_dim.extent_est >= tx_blk * 2) {
                std::string xtile = make_unique_var("pg_xtile", used_vars);
                std::string xti = make_unique_var("pg_xti", used_vars);
                TailStrategy t_out = select_tail_strategy(0, false, sel.vec_safe_ext, tx_blk, target, false);
                st.splits.push_back({vec_dim.var, xo_var, xtile, tx_blk, t_out, false});
                TailStrategy t_in = select_tail_strategy(0, false, (std::min)(sel.vec_safe_ext, int64_t{tx_blk}),
                                                         sel.v_lanes, target, false);
                st.splits.push_back({xtile, xti, xi_var, sel.v_lanes, t_in, false});
                st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
                xoi_var = xti;
            } else {
                TailStrategy tx = select_tail_strategy(0, false, sel.vec_safe_ext, sel.v_lanes, target, false);
                st.splits.push_back({vec_dim.var, xo_var, xi_var, sel.v_lanes, tx, false});
                st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
            }
        } else if (ux > 1) {
            std::string xvec = make_unique_var("pg_xvec", used_vars);
            xoi_var = make_unique_var("pg_xoi", used_vars);
            TailStrategy t1 = select_tail_strategy(0, false, sel.vec_safe_ext, sel.v_lanes * ux, target, false);
            st.splits.push_back({vec_dim.var, xo_var, xvec, sel.v_lanes * ux, t1, false});
            st.splits.push_back({xvec, xoi_var, xi_var, sel.v_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
            st.bindings.push_back({xoi_var, LoopAnnotation::Unroll, false});
        } else if (cpu_cfg.tile_x > sel.v_lanes &&
                   vec_dim.extent_est >= static_cast<int64_t>(cpu_cfg.tile_x) * 2) {
            const int align_x = std::lcm(sel.v_lanes, qx);
            int eff_tile_x = cpu_cfg.tile_x;
            // On internal checkpoints with halo expansion (`w + apron`), absorb <= 25% boundary
            // sliver into the task width so `ceil(ext / tx)` avoids adding an extra sliver wave.
            if (!node.is_output && eff_tile_x >= 128) {
                const int64_t nx_fit = vec_dim.extent_est / eff_tile_x;
                const int64_t rem_x = vec_dim.extent_est - nx_fit * eff_tile_x;
                if (nx_fit >= 2 && rem_x > 0 && rem_x * 4 <= nx_fit * eff_tile_x) {
                    eff_tile_x = static_cast<int>((vec_dim.extent_est + nx_fit - 1) / nx_fit);
                }
            }
            const int tx_l2 = ((eff_tile_x + align_x - 1) / align_x) * align_x;
            tx_outer_used = tx_l2;
            std::string xtile = make_unique_var("pg_xtile", used_vars);
            std::string xti = make_unique_var("pg_xti", used_vars);
            TailStrategy t_outer = select_tail_strategy(0, false, sel.vec_safe_ext, tx_l2, target, true);
            st.splits.push_back({vec_dim.var, xo_var, xtile, tx_l2, t_outer, false});
            TailStrategy t2 = select_tail_strategy(0, false, (std::min)(sel.vec_safe_ext, int64_t{tx_l2}), sel.v_lanes, target, false);
            st.splits.push_back({xtile, xti, xi_var, sel.v_lanes, t2, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
            xoi_var = xti;
        } else {
            const bool xo_becomes_par = (y_idx < 0 && node.estimated_root_points >= 256);
            TailStrategy tx = select_tail_strategy(0, false, sel.vec_safe_ext, sel.v_lanes, target, xo_becomes_par);
            st.splits.push_back({vec_dim.var, xo_var, xi_var, sel.v_lanes, tx, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
        }
    } else {
        xo_var = vec_dim.var;
    }

    // Always place `sec_idx` innermost when contiguous in memory (`sec_idx == 0`, interleaved output
    // stride, or small specialized output channel) to constant-fold `mux(c, ...)` and prevent outer
    // channel loops from triggering $C\times$ recomputation of channel-independent producers.
    std::string co_var;
    std::string ci_var;
    std::string serial_inner_c;
    const bool specialized_output_sec =
        (node.is_output && dims.pure_dims.size() == 3 &&
         gtune.specialize_max_const_extent > 0 && sel.sec_idx >= 0 &&
         dims.pure_dims[sel.sec_idx].extent_est >= 2 &&
         dims.pure_dims[sel.sec_idx].extent_est <= gtune.specialize_max_const_extent);
    const bool force_inner_sec =
        (sel.sec_idx == 0 || node.has_interleaved_output_stride);
    const bool do_inner_sec = (sel.sec_idx >= 0 && sel.sec_idx != y_idx &&
                               (force_inner_sec || cpu_cfg.inner_permute_non_stride1));
    if (do_inner_sec) {
        const int c_ext = static_cast<int>(dims.pure_dims[sel.sec_idx].extent_est);
        const int c_unroll_cap = specialized_output_sec ?
                                     (std::max)(gtune.specialize_max_const_extent, sel.reg_unroll_cap) :
                                     sel.reg_unroll_cap;
        if ((force_inner_sec || dims.pure_dims[sel.sec_idx].is_constant || specialized_output_sec) &&
            c_ext <= c_unroll_cap) {
            std::tie(co_var, ci_var) = split_and_unroll(st, dims.pure_dims[sel.sec_idx].var, c_ext, "pg_co", "pg_ci", used_vars);
        } else {
            serial_inner_c = dims.pure_dims[sel.sec_idx].var;
        }
    }

    std::string yo_var;
    std::string yi_var;
    std::string yii_var;
    int ty_used = 1;
    bool yi_unrolled = false;
    if (y_idx >= 0) {
        const DimBound &dy = dims.pure_dims[y_idx];
        int req_ty = choose_cpu_tile_rows(node, dims, sel, y_idx, tx_outer_used, want_transpose_l1, do_inner_sec,
                                          hw, cpu_cfg, gtune);
        if (qy > 1 && req_ty > 1) {
            req_ty = ((req_ty + qy - 1) / qy) * qy;
        }
        if (req_ty >= 2 && dy.extent_est > req_ty) {
            ty_used = req_ty;
            yo_var = make_unique_var("pg_yo", used_vars);
            yi_var = make_unique_var("pg_yi", used_vars);
            const TailStrategy ty_tail =
                (cpu_cfg.unroll_y > 1 && dy.extent_est >= static_cast<int64_t>(ty_used) * 2) ?
                    select_tail_strategy(0, false, dy.extent_est, ty_used, target, false) :
                    TailStrategy::GuardWithIf;
            st.splits.push_back({dy.var, yo_var, yi_var, ty_used, ty_tail, false});

            if (want_transpose_l1 && ty_used >= sel.v_lanes) {
                const int tr_k = clamp_int(sel.v_lanes, 2, 8);
                if (ty_used > tr_k) {
                    std::string yoi = make_unique_var("pg_yoi", used_vars);
                    yii_var = make_unique_var("pg_yii", used_vars);
                    st.splits.push_back({yi_var, yoi, yii_var, tr_k, TailStrategy::GuardWithIf, false});
                    st.bindings.push_back({yii_var, LoopAnnotation::Vectorize, false});
                    yi_var = yoi;
                } else {
                    st.bindings.push_back({yi_var, LoopAnnotation::Vectorize, false});
                }
            } else if (!want_transpose_l1 && cpu_cfg.unroll_y > 1 &&
                       ty_used <= (std::max)(1, eff_unroll_cap / ux)) {
                st.bindings.push_back({yi_var, LoopAnnotation::Unroll, false});
                yi_unrolled = true;
            } else if (!want_transpose_l1 &&
                       y_idx < static_cast<int>(node.phase_period_per_dim.size())) {
                // Extension 2: Unroll modular AST phase period `py` (e.g. Bayer/deinterleave `y % 2`)
                // inside the scanline strip so Halide's `Simplify`/`Deinterleave` folds phase branches.
                const int py = node.phase_period_per_dim[y_idx];
                if (py >= 2 && py <= 4 && ty_used >= py * 2 && (ty_used % py) == 0 &&
                    py <= (std::max)(1, eff_unroll_cap / ux)) {
                    std::string yio;
                    std::tie(yio, yii_var) = split_and_unroll(st, yi_var, py, "pg_yio", "pg_yii", used_vars);
                    yi_var = yio;
                }
            }
        } else {
            yo_var = dy.var;
        }
    }

    int z_unroll_idx = -1;
    std::string zo_var;
    std::string zi_var;
    int uz_used = 1;
    if (!want_transpose_l1 && cpu_cfg.unroll_c > 1 && dims.pure_dims.size() >= 3) {
        const int rem_z = (std::max)(1, eff_unroll_cap / (ux * (yi_unrolled ? ty_used : 1)));
        if (rem_z >= 2) {
            for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
                if (i == sel.vec_idx || i == y_idx || (do_inner_sec && i == sel.sec_idx)) {
                    continue;
                }
                if (dims.pure_dims[i].extent_est >= static_cast<int64_t>(cpu_cfg.unroll_c) * 2) {
                    const int uz = (std::min)(cpu_cfg.unroll_c, rem_z);
                    if (uz >= 2) {
                        z_unroll_idx = i;
                        uz_used = uz;
                        std::tie(zo_var, zi_var) = split_and_unroll(st, dims.pure_dims[i].var, uz, "pg_zo", "pg_zi", used_vars);
                    }
                    break;
                }
            }
        }
    }

    const bool fuse_xo_yo = (tx_outer_used > 0) && !xo_var.empty() && !yo_var.empty();
    const bool micro_tiled = (want_transpose_l1 || ux > 1 || yi_unrolled || uz_used > 1) && (tx_outer_used == 0);

    if (!ci_var.empty() && (sel.sec_idx == 0 || node.has_interleaved_output_stride)) {
        st.reorder_vars.push_back(ci_var);
        if (!co_var.empty()) {
            st.reorder_vars.push_back(co_var);
        }
        if (!xi_var.empty()) {
            st.reorder_vars.push_back(xi_var);
        }
    } else {
        if (!xi_var.empty()) {
            st.reorder_vars.push_back(xi_var);
        }
        if (!ci_var.empty()) {
            st.reorder_vars.push_back(ci_var);
        }
        if (!co_var.empty()) {
            st.reorder_vars.push_back(co_var);
        }
    }

    if (!yii_var.empty()) {
        st.reorder_vars.push_back(yii_var);
    } else if (want_transpose_l1 && !yi_var.empty()) {
        st.reorder_vars.push_back(yi_var);
    }

    if (!xoi_var.empty()) {
        st.reorder_vars.push_back(xoi_var);
    }
    if (!micro_tiled && !xo_var.empty() && !fuse_xo_yo && y_idx >= 0) {
        st.reorder_vars.push_back(xo_var);
    }
    if (!serial_inner_c.empty()) {
        st.reorder_vars.push_back(serial_inner_c);
    }
    if (!yi_var.empty() && (!want_transpose_l1 || !yii_var.empty())) {
        st.reorder_vars.push_back(yi_var);
    }
    if (!zi_var.empty()) {
        st.reorder_vars.push_back(zi_var);
    }
    if (micro_tiled && !xo_var.empty()) {
        st.reorder_vars.push_back(xo_var);
    }

    std::vector<std::string> outer_dims;
    if (fuse_xo_yo && !node.is_output && dims.pure_dims.size() >= 4 &&
        !node.has_slice_independent_pyramid) {
        // On 2D spatial tiles (`tx_outer_used > 0`), place extra channel/grid axes (`z, c`)
        // INSIDE `(xo_var, yo_var)` so `fuse(xo_var, yo_var, pg_par)` actually parallelizes the
        // 2D spatial tile grid and allows scatter-pinned 3D/4D producers (e.g. histogram grids and
        // their blurs) to fuse per `(xo, yo)` tile in L1/L2 cache.
        if (!zo_var.empty()) {
            outer_dims.push_back(zo_var);
        }
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (i == sel.vec_idx || i == y_idx || i == z_unroll_idx || (do_inner_sec && i == sel.sec_idx)) {
                continue;
            }
            outer_dims.push_back(dims.pure_dims[i].var);
        }
        outer_dims.push_back(xo_var);
        outer_dims.push_back(yo_var);
    } else {
        if (fuse_xo_yo) {
            outer_dims.push_back(xo_var);
        }
        if (!yo_var.empty()) {
            outer_dims.push_back(yo_var);
        } else if (!xo_var.empty() && y_idx < 0) {
            outer_dims.push_back(xo_var);
        }
        if (!zo_var.empty()) {
            outer_dims.push_back(zo_var);
        }
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (i == sel.vec_idx || i == y_idx || i == z_unroll_idx || (do_inner_sec && i == sel.sec_idx)) {
                continue;
            }
            outer_dims.push_back(dims.pure_dims[i].var);
        }
    }
    for (const std::string &od : outer_dims) {
        st.reorder_vars.push_back(od);
    }

    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    const bool worthwhile_parallel =
        (eff_threads > 1) && (estimate_stage_work_ops(node, dims, st.stage_index) >= gtune.min_parallel_work_ops);

    if (worthwhile_parallel && !outer_dims.empty()) {
        int64_t outermost_tasks = 1;
        if (y_idx >= 0 && outer_dims.back() == yo_var) {
            outermost_tasks = (dims.pure_dims[y_idx].extent_est + ty_used - 1) / ty_used;
        } else if (outer_dims.back() == xo_var && tx_outer_used > 0) {
            outermost_tasks = (vec_dim.extent_est + tx_outer_used - 1) / tx_outer_used;
        } else {
            for (const DimBound &db : dims.pure_dims) {
                if (db.var == outer_dims.back()) {
                    outermost_tasks = db.extent_est;
                    break;
                }
            }
        }

        if ((fuse_xo_yo ||
             (cpu_cfg.fuse_outer_parallel &&
              static_cast<double>(outermost_tasks) < gtune.parallel_deficit_core_mult * eff_threads)) &&
            outer_dims.size() >= 2) {
            const std::string &v_inner_par = outer_dims[outer_dims.size() - 2];
            const std::string &v_outer_par = outer_dims[outer_dims.size() - 1];
            std::string par_var = make_unique_var("pg_par", used_vars);
            st.fuses.push_back({v_inner_par, v_outer_par, par_var});
            st.bindings.push_back({par_var, LoopAnnotation::Parallel, false});
        } else if (outermost_tasks >= 2) {
            st.bindings.push_back({outer_dims.back(), LoopAnnotation::Parallel, false});
        }
    }

    spec.tile_x = tx_outer_used > 0 ? tx_outer_used : (sel.v_lanes * ux);
    spec.tile_y = ty_used;
    spec.unroll_factor = ux * (yi_unrolled ? ty_used : 1) * uz_used;
}

// Schedules a nested (`ComputeAt` / `StoreAtComputeAt`) CPU pure stage with SIMD vectorization
// and optional constant-channel unrolling. Mutates `spec` (`tile_x`, `tile_y`, `unroll_factor`),
// `st`, and `used_vars`.
void apply_cpu_nested_tiling(FuncScheduleSpec &spec,
                             StageScheduleSpec &st,
                             const FuncNode &node,
                             const StageDimsInfo &dims,
                             const CPUVectorDims &sel,
                             const Target &target,
                             const CPUCandidateConfig &cpu_cfg,
                             const std::vector<int64_t> *compute_box_extents,
                             std::set<std::string> &used_vars) {
    // When the exact `box_required` extent `W` at `compute_at` satisfies `W >= 2 * V`
    // (and `vec_safe_ext >= 2 * V`), `[min + W - V, min + W - 1]` is a subset of `[min, min + W - 1]`,
    // so `ShiftInwards` is bounds-preserving and avoids masked-load predication and `LoopPartitioning`
    // IR growth. Sub-vector or transposed slices (`W < 2 * V`) use `GuardWithIf`.
    const DimBound &vec_dim = dims.pure_dims[sel.vec_idx];
    std::string xo_var;
    std::string xi_var;
    if (sel.v_lanes >= 2) {
        xo_var = make_unique_var(kVecTileOuterPrefix, used_vars);
        xi_var = make_unique_var("pg_xi", used_vars);
        const bool can_shift_nested = (!HardwareCapabilities::from_target(target).sanitizer_active &&
                                       sel.comp_vec_ext >= 2 * static_cast<int64_t>(sel.v_lanes) &&
                                       sel.vec_safe_ext >= 2 * static_cast<int64_t>(sel.v_lanes));
        const TailStrategy nested_tail = can_shift_nested ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf;
        st.splits.push_back({vec_dim.var, xo_var, xi_var, sel.v_lanes, nested_tail, false});
        st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
    }

    std::string co_var;
    std::string ci_var;
    if (sel.sec_idx >= 0 &&
        (sel.sec_idx == 0 || (cpu_cfg.inner_permute_non_stride1 && dims.pure_dims[sel.sec_idx].is_constant)) &&
        dims.pure_dims[sel.sec_idx].extent_est <= sel.reg_unroll_cap) {
        const int c_ext = static_cast<int>(dims.pure_dims[sel.sec_idx].extent_est);
        std::tie(co_var, ci_var) = split_and_unroll(st, dims.pure_dims[sel.sec_idx].var, c_ext, "pg_co", "pg_ci", used_vars);
    }

    int phase_y_idx = -1;
    std::string py_outer;
    std::string py_inner;
    for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
        if (i == sel.vec_idx || i == sel.sec_idx || i >= static_cast<int>(node.phase_period_per_dim.size())) {
            continue;
        }
        const int py = node.phase_period_per_dim[i];
        const int64_t cy_ext = (compute_box_extents && static_cast<size_t>(i) < compute_box_extents->size()) ?
                                   (*compute_box_extents)[i] :
                                   int64_t{0};
        if (py >= 2 && py <= 4 && py <= sel.reg_unroll_cap && cy_ext >= static_cast<int64_t>(py) * 2) {
            phase_y_idx = i;
            std::tie(py_outer, py_inner) = split_and_unroll(st, dims.pure_dims[i].var, py, "pg_pyo", "pg_pyi", used_vars);
            break;
        }
    }

    if (!xi_var.empty() || !ci_var.empty() || !py_inner.empty()) {
        if (!ci_var.empty() && sel.sec_idx == 0) {
            st.reorder_vars.push_back(ci_var);
            if (!xi_var.empty()) {
                st.reorder_vars.push_back(xi_var);
            }
        } else {
            if (!xi_var.empty()) {
                st.reorder_vars.push_back(xi_var);
            }
            if (!ci_var.empty()) {
                st.reorder_vars.push_back(ci_var);
            }
        }
        if (!py_inner.empty()) {
            st.reorder_vars.push_back(py_inner);
        }
        if (!xo_var.empty()) {
            st.reorder_vars.push_back(xo_var);
        }
        if (!co_var.empty()) {
            st.reorder_vars.push_back(co_var);
        }
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (i == sel.vec_idx && !xi_var.empty()) {
                continue;
            }
            if (i == sel.sec_idx && !ci_var.empty()) {
                continue;
            }
            if (i == phase_y_idx && !py_outer.empty()) {
                st.reorder_vars.push_back(py_outer);
                continue;
            }
            st.reorder_vars.push_back(dims.pure_dims[i].var);
        }
    }

    spec.tile_x = sel.v_lanes;
    spec.tile_y = (spec.placement == PlacementKind::StoreAtComputeAt) ? 1 : (std::max)(1, cpu_cfg.tile_y);
    spec.unroll_factor = 1;
}

// Applies Rule 2 to the pure Stage 0 of `node`. Mutates `spec`.
void apply_canonical_tiling(FuncScheduleSpec &spec,
                            const FuncNode &node,
                            const TraceReport *trace,
                            const Target &target,
                            const HardwareProfile &hw,
                            const CPUCandidateConfig &cpu_cfg,
                            const GPUCandidateConfig &gpu_cfg,
                            const GrammarConfig &gtune,
                            const std::vector<int64_t> *compute_box_extents) {
    spec.stages.clear();
    if (is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
        return;
    }

    if (num_func_stages(node) <= 0) {
        return;
    }

    const HardwareCapabilities target_caps = HardwareCapabilities::from_target(target);
    if (target_caps.is_gpu) {
        // Prevent PartitionLoops from splitting any GPU stage (ComputeRoot, GPUShared, or Register)
        // around boundary-clamp conditions before FuseGPUThreadLoops injects `gpu_thread_barrier()`,
        // which otherwise creates thread-divergent barriers and exponential NVPTX loop duplication.
        spec.never_partition_all = true;
    }

    const bool has_pure_def = !node.stages.empty() && node.stages[0].is_pure;
    if (!has_pure_def || is_pure_undef_stage(node, 0)) {
        return;
    }

    const StageDimsInfo dims = extract_stage_dims(node, trace, 0);
    if (dims.pure_dims.empty()) {
        spec.tile_x = 1;
        spec.tile_y = 1;
        spec.unroll_factor = 1;
        return;
    }

    std::set<std::string> used_vars = collect_all_func_var_names(node, trace);
    StageScheduleSpec st;
    st.stage_index = 0;

    if (target_caps.is_gpu) {
        const bool portable_wg_cap = target_caps.portable_gpu_workgroup_cap;
        int max_threads = gpu_max_threads(hw, gtune);
        if (portable_wg_cap) {
            max_threads = (std::min)(max_threads, gtune.portable_gpu_max_workgroup);
        }
        const int warp = gpu_warp(hw);

        const bool is_reuse_block_reg =
            (spec.memory_type == MemoryType::Register &&
             gpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
             node.preferred_reuse_lane_dim >= 0 &&
             dims.pure_dims.size() >= 3 &&
             compute_box_extents != nullptr &&
             static_cast<size_t>(node.preferred_reuse_lane_dim) < compute_box_extents->size() &&
             (*compute_box_extents)[node.preferred_reuse_lane_dim] >= 8);
        const bool is_spatial_block_reg =
            (spec.memory_type == MemoryType::Register &&
             gpu_cfg.bx >= 2 && gpu_cfg.by >= 2 &&
             compute_box_extents != nullptr && compute_box_extents->size() >= 2 &&
             (*compute_box_extents)[0] >= gpu_cfg.bx &&
             (*compute_box_extents)[1] >= gpu_cfg.by);

        if (spec.placement == PlacementKind::ComputeRoot) {
            apply_gpu_root_tiling(spec, st, node, target, dims, hw, gpu_cfg, gtune, max_threads, warp, used_vars);
        } else if (spec.memory_type == MemoryType::GPUShared) {
            apply_gpu_shared_tiling(spec, st, dims, gpu_cfg, max_threads, used_vars);
        } else if (is_reuse_block_reg || is_spatial_block_reg) {
            apply_gpu_block_register_tiling(
                spec, st, node, dims, compute_box_extents, gpu_cfg, gtune, target, hw, warp, used_vars);
        } else {
            apply_gpu_thread_local_tiling(spec, st, dims, compute_box_extents, gtune, used_vars);
        }
    } else {
        // Module 3 (`TensorTiler` 3D Channel-First CPU Micro-Kernel):
        if (!(cpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
              apply_cpu_nd_channel_first_tiling(
                  spec, st, node, dims, /*is_update_stage=*/false,
                  target, hw, cpu_cfg, gtune, used_vars, compute_box_extents))) {
            CPUCandidateConfig eff_cpu_cfg = cpu_cfg;
            if (node.has_slice_independent_pyramid && spec.placement == PlacementKind::ComputeRoot) {
                // Keep spatial `(x, y)` unsplit inside outer `(z, c)` slice-parallel pyramid cones
                // so clamped downsampling/upsampling octaves fuse in L2 without `TrimNoOps` blowup.
                eff_cpu_cfg.tile_x = 0;
                eff_cpu_cfg.tile_y = static_cast<int>((std::min)(int64_t{4096},
                                                                 dims.pure_dims.size() >= 2 ? dims.pure_dims[1].extent_est : int64_t{1}));
                eff_cpu_cfg.fuse_outer_parallel = true;
            }
            const CPUVectorDims sel = select_cpu_vector_and_secondary_dims(
                spec, node, dims, trace, hw, eff_cpu_cfg, gtune, compute_box_extents);
            if (spec.placement == PlacementKind::ComputeRoot) {
                apply_cpu_root_tiling(spec, st, node, dims, sel, target, hw, eff_cpu_cfg, gtune, used_vars);
            } else {
                apply_cpu_nested_tiling(
                    spec, st, node, dims, sel, target, eff_cpu_cfg, compute_box_extents, used_vars);
            }
        }
    }

    if (!st.splits.empty() || !st.reorder_vars.empty() || !st.fuses.empty() || !st.bindings.empty()) {
        spec.stages.push_back(std::move(st));
    }

    // Prevent 3x `PartitionLoops` IR explosion on stages with large AST / `mux` trees (>= 64 ops/pt).
    int64_t stage_ops_per_pt = 0;
    bool has_wide_mux = false;
    for (const StageAnalysis &sa : node.stages) {
        stage_ops_per_pt += sa.ops.total_alu_ops();
        if (sa.rvar_mux_branch_factor >= 4) {
            has_wide_mux = true;
        }
    }
    if (stage_ops_per_pt >= 64 || has_wide_mux) {
        spec.never_partition_all = true;
    }

    if (spec.placement == PlacementKind::ComputeRoot && node.is_output) {
        populate_output_specializations(spec, node, gtune);
    }
}

}  // namespace

void apply_stage_schedules(FuncScheduleSpec &spec,
                           const FuncNode &node,
                           const TraceReport *trace,
                           const Target &target,
                           const HardwareProfile &hw,
                           const CPUCandidateConfig &cpu_cfg,
                           const GPUCandidateConfig &gpu_cfg,
                           const GrammarConfig &gtune,
                           const std::vector<int64_t> *compute_box_extents) {
    apply_canonical_tiling(spec, node, trace, target, hw, cpu_cfg, gpu_cfg, gtune, compute_box_extents);
    apply_rdom_decomposition(spec, node, trace, target, hw, cpu_cfg, gpu_cfg, gtune, compute_box_extents);
}

TailStrategy select_tail_strategy(int stage_index,
                                  bool is_rvar,
                                  int64_t safe_extent,
                                  int factor,
                                  const Target &target,
                                  bool outer_is_parallel) {
    const HardwareCapabilities caps = HardwareCapabilities::from_target(target);
    if (stage_index >= 1 || is_rvar || caps.is_gpu) {
        return TailStrategy::GuardWithIf;
    }
    if (outer_is_parallel && caps.sanitizer_active) {
        return TailStrategy::GuardWithIf;
    }
    if (safe_extent >= 2 * static_cast<int64_t>(factor)) {
        return TailStrategy::ShiftInwards;
    }
    return TailStrategy::GuardWithIf;
}

namespace {

int snap_to_quantum(int val, int q, int max_val) {
    q = (std::max)(1, q);
    if (q >= max_val) {
        return (std::max)(1, max_val);
    }
    int snapped = ((val + q / 2) / q) * q;
    if (snapped < q) {
        snapped = q;
    }
    if (snapped > max_val) {
        snapped = (max_val / q) * q;
        if (snapped < 1) {
            snapped = (std::max)(1, max_val);
        }
    }
    return snapped;
}

int nearest_aligned_divisor(int64_t extent, int target, int q) {
    if (extent <= 1 || target <= 0) {
        return 0;
    }
    q = (std::max)(1, q);
    const int lo = (std::max)(q, target / 2);
    const int hi = static_cast<int>((std::min)(extent, static_cast<int64_t>(target) * 2));
    int best = 0;
    int best_dist = std::numeric_limits<int>::max();
    // Search multiples of q in [lo, hi] that divide `extent` exactly.
    int start = ((lo + q - 1) / q) * q;
    if (hi >= start && (hi - start) / q <= 256) {
        for (int d = start; d <= hi; d += q) {
            if (d >= 1 && extent % d == 0) {
                int dist = std::abs(d - target);
                if (dist < best_dist) {
                    best_dist = dist;
                    best = d;
                }
            }
        }
    }
    return best;
}

}  // namespace

std::vector<int> synthesize_inner_vector_factors(int64_t extent,
                                                 int elem_bytes,
                                                 int natural_v,
                                                 int cache_line_bytes,
                                                 int max_vec_mult) {
    const int v = (std::max)(1, natural_v);
    const int64_t ext = (std::max)(int64_t{1}, extent);
    if (ext <= 1 || v <= 1) {
        return {1};
    }

    std::set<int> cands;
    cands.insert(effective_vector_lanes(v, ext));

    const int max_m = clamp_int(max_vec_mult, 1, 8);
    for (int m = 1; m <= max_m; m *= 2) {
        int kv = v * m;
        if (kv <= ext) {
            cands.insert(kv);
        }
    }

    const int cl_elems = (std::max)(v, cache_line_bytes / (std::max)(1, elem_bytes));
    if (cl_elems <= ext && cl_elems <= v * max_m && (cl_elems % v) == 0) {
        cands.insert(cl_elems);
    }

    // Exact divisor of `ext` that is a multiple of `v` up to `v * max_m`.
    for (int m = 1; m <= max_m; ++m) {
        int kv = v * m;
        if (kv <= ext && (ext % kv) == 0) {
            cands.insert(kv);
        }
    }

    return std::vector<int>(cands.begin(), cands.end());
}

std::vector<int> synthesize_outer_tile_factors(int64_t extent,
                                               int align_quantum,
                                               int64_t row_stride_bytes,
                                               int active_buffers,
                                               const HardwareProfile &hw,
                                               const GrammarConfig &gtune) {
    const int max_ext = static_cast<int>((std::min)(int64_t{4096}, (std::max)(int64_t{1}, extent)));
    if (max_ext <= 1) {
        return {1};
    }
    const int q = clamp_int(align_quantum, 1, max_ext);
    const int64_t stride_b = (std::max)(int64_t{64}, row_stride_bytes);
    const int64_t n_buf = (std::max)(1, active_buffers);
    const int64_t l1_b = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                             hw.cache_hierarchy.l1d_bytes_per_core :
                             32768;
    const int smt = (std::max)(1, hw.core_topology.smt_threads_per_core);
    const int cluster = hw.cache_hierarchy.l2_shared_across_cluster ?
                            (std::max)(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                            1;
    const int64_t l2_per_thread = (hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                       hw.cache_hierarchy.l2_bytes_per_core :
                                       1048576) /
                                  (std::max)(1, cluster * smt);
    const int64_t page_b = hw.cache_hierarchy.page_size_bytes > 0 ?
                               hw.cache_hierarchy.page_size_bytes :
                               4096;
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());

    // Collect principled hardware & partition boundary targets.
    std::vector<int> anchors;
    const double l1_frac = gtune.l1d_budget_fraction;
    const double l2_frac = gtune.l2_budget_fraction;
    const int b_l1 = clamp_int(
        static_cast<int>((static_cast<double>(l1_b) * l1_frac) / static_cast<double>(n_buf * stride_b)),
        1, max_ext);
    const int b_l2 = clamp_int(
        static_cast<int>((static_cast<double>(l2_per_thread) * l2_frac) / static_cast<double>(n_buf * stride_b)),
        1, max_ext);
    const int b_page = clamp_int(static_cast<int>(page_b / stride_b), 1, max_ext);
    anchors.push_back(b_page);
    anchors.push_back(b_l1);
    anchors.push_back(b_l2);

    const int p_cores = (std::max)(1, hw.core_topology.performance_cores);
    const int sqrt_cores = (std::max)(2, static_cast<int>(std::llround(std::sqrt(static_cast<double>(p_cores)))));
    const int sqrt_threads = (std::max)(2, static_cast<int>(std::llround(std::sqrt(static_cast<double>(eff_threads)))));
    for (int g_div : {sqrt_cores, sqrt_threads, sqrt_cores * 2}) {
        if (g_div >= 2) {
            anchors.push_back(clamp_int(static_cast<int>((extent + g_div - 1) / g_div), 1, max_ext));
        }
    }

    for (int wave : {1, 2, 4}) {
        int denom = eff_threads * wave;
        int b_wave = clamp_int(static_cast<int>((extent + denom - 1) / denom), 1, max_ext);
        anchors.push_back(b_wave);
    }

    std::set<int> raw;
    // Include minimal quantum strip (q or 1) for L1 single-strip fusion.
    raw.insert(q);

    for (int a : anchors) {
        int sq = snap_to_quantum(a, q, max_ext);
        raw.insert(sq);
        int div = nearest_aligned_divisor(extent, a, q);
        if (div >= q && div <= max_ext) {
            raw.insert(div);
        }
        int p2_hi = next_power_of_two_int(a);
        int p2_lo = (std::max)(1, p2_hi / 2);
        raw.insert(snap_to_quantum(p2_lo, q, max_ext));
        raw.insert(snap_to_quantum(p2_hi, q, max_ext));
    }

    std::vector<int> sorted(raw.begin(), raw.end());
    const int cap = (std::max)(2, gtune.max_splits_per_axis);
    if (static_cast<int>(sorted.size()) <= cap) {
        return sorted;
    }

    // Evenly stratify across the log-spaced spanning set so every hardware regime is represented.
    std::vector<int> stratified;
    stratified.reserve(static_cast<size_t>(cap));
    for (int i = 0; i < cap; ++i) {
        size_t pos = static_cast<size_t>(
            std::llround(static_cast<double>(i) * static_cast<double>(sorted.size() - 1) /
                         static_cast<double>(cap - 1)));
        if (stratified.empty() || stratified.back() != sorted[pos]) {
            stratified.push_back(sorted[pos]);
        }
    }
    return stratified;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
