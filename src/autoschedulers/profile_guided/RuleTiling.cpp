#include "RuleTiling.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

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
                           const GrammarTuningConfig &gtune,
                           int max_threads,
                           int warp,
                           std::set<std::string> &used_vars) {
    // Prevent PartitionLoops from splitting clamped stencil GPU kernels into multiple launches.
    spec.never_partition_all = true;

    const int reg_unroll_cap = max_live_ssa_unroll(
        node, 0, hw, /*is_gpu=*/true, gtune.register_accum_utilization_cap);

    // Law 2 (Operand Reuse-Matrix Axis Selection on GPU):
    // When `node.preferred_reuse_lane_dim >= 0` has >= `warp` lanes (e.g., `c` at dim 0 in
    // `conv_layer(c, x, y, n)` or dim 2 in `conv(x, y, c, n)`), bind that high-reuse axis to
    // `GPULane`/`GPUThread` so filter reads coalesce across the warp and input activations
    // broadcast across all 32 lanes while unrolling orthogonal `(cx, cy)` spatial tiles in registers.
    if (gpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
        node.preferred_reuse_lane_dim >= 0 &&
        static_cast<size_t>(node.preferred_reuse_lane_dim) < dims.pure_dims.size() &&
        dims.pure_dims[node.preferred_reuse_lane_dim].extent_est >= warp &&
        dims.pure_dims.size() >= 3) {
        const int lane_idx = node.preferred_reuse_lane_dim;
        int sp0 = -1;
        int sp1 = -1;
        for (int d = 0; d < static_cast<int>(dims.pure_dims.size()); ++d) {
            if (d == lane_idx) {
                continue;
            }
            if (sp0 < 0) {
                sp0 = d;
            } else if (sp1 < 0) {
                sp1 = d;
                break;
            }
        }
        const int acc_cap = clamp_int(
            static_cast<int>(std::floor(gtune.register_accum_utilization_cap *
                                        (hw.gpu.max_registers_per_thread > 0 ?
                                             (std::min)(64, hw.gpu.max_registers_per_thread) :
                                             32))),
            2, 32);
        const int req_cx = gpu_cfg.coarsen_x > 1 ? gpu_cfg.coarsen_x : 4;
        const int req_cy = gpu_cfg.coarsen_y > 1 ? gpu_cfg.coarsen_y : 4;
        const int cx = (dims.pure_dims[sp0].extent_est >= req_cx * 2) ?
                           clamp_int(req_cx, 1, (std::min)(gtune.max_register_tile_dim, acc_cap)) :
                           1;
        const int cy = (dims.pure_dims[sp1].extent_est >= req_cy * 2) ?
                           clamp_int(req_cy, 1, (std::min)(gtune.max_register_tile_dim, (std::max)(1, acc_cap / cx))) :
                           1;

        std::string bx_var = dims.pure_dims[sp0].var;
        std::string txi_var;
        if (cx > 1) {
            bx_var = make_unique_var("pg_bx", used_vars);
            txi_var = make_unique_var("pg_txi", used_vars);
            st.splits.push_back({dims.pure_dims[sp0].var, bx_var, txi_var, cx, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({txi_var, LoopAnnotation::Unroll, false});
        }
        std::string by_var = dims.pure_dims[sp1].var;
        std::string tyi_var;
        if (cy > 1) {
            by_var = make_unique_var("pg_by", used_vars);
            tyi_var = make_unique_var("pg_tyi", used_vars);
            st.splits.push_back({dims.pure_dims[sp1].var, by_var, tyi_var, cy, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({tyi_var, LoopAnnotation::Unroll, false});
        }

        std::string co_var = make_unique_var("pg_co", used_vars);
        std::string tx_var = make_unique_var("pg_tx", used_vars);
        st.splits.push_back({dims.pure_dims[lane_idx].var, co_var, tx_var, warp, TailStrategy::GuardWithIf, false});

        if (!txi_var.empty()) {
            st.reorder_vars.push_back(txi_var);
        }
        if (!tyi_var.empty()) {
            st.reorder_vars.push_back(tyi_var);
        }
        st.reorder_vars.push_back(tx_var);
        st.reorder_vars.push_back(bx_var);
        st.reorder_vars.push_back(by_var);

        std::vector<std::string> extra_outer = {co_var};
        st.reorder_vars.push_back(co_var);
        for (int d = 0; d < static_cast<int>(dims.pure_dims.size()); ++d) {
            if (d == lane_idx || d == sp0 || d == sp1) {
                continue;
            }
            extra_outer.push_back(dims.pure_dims[d].var);
            st.reorder_vars.push_back(dims.pure_dims[d].var);
        }

        const LoopAnnotation lane_ann =
            (gpu_cfg.use_gpu_lanes && target_supports_gpu_lanes(target, hw)) ?
                LoopAnnotation::GPULane :
                LoopAnnotation::GPUThread;
        st.bindings.push_back({tx_var, lane_ann, false});
        st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
        st.bindings.push_back({by_var, LoopAnnotation::GPUBlock, false});
        if (extra_outer.size() == 1) {
            st.bindings.push_back({extra_outer[0], LoopAnnotation::GPUBlock, false});
        } else {
            std::string cur = extra_outer[0];
            for (size_t i = 1; i < extra_outer.size(); ++i) {
                std::string fz = make_unique_var("pg_bz", used_vars);
                st.fuses.push_back({cur, extra_outer[i], fz});
                cur = fz;
            }
            st.bindings.push_back({cur, LoopAnnotation::GPUBlock, false});
        }
        spec.tile_x = cx;
        spec.tile_y = cy;
        spec.unroll_factor = cx * cy;
        return;
    }

    int spatial0 = 0;
    int inner_unroll_idx = -1;
    int inner_serial_idx = -1;
    std::string unrolled_tiny_inner;
    std::string unrolled_tiny_outer;

    if (dims.pure_dims.size() >= 3) {
        const bool specialized_back_c =
            (node.is_output && dims.pure_dims.size() == 3 &&
             gpu_cfg.coarsen_x <= 1 && gpu_cfg.coarsen_y <= 1 &&
             gtune.specialize_max_const_extent > 0 &&
             dims.pure_dims.back().extent_est >= 2 &&
             dims.pure_dims.back().extent_est <= (std::min)(gtune.specialize_max_const_extent, reg_unroll_cap));
        if (dims.pure_dims[0].extent_est >= 2 &&
            dims.pure_dims[0].extent_est <= reg_unroll_cap &&
            dims.pure_dims[1].extent_est > dims.pure_dims[0].extent_est * 2) {
            inner_unroll_idx = 0;
            spatial0 = 1;
        } else if (((dims.pure_dims.back().is_constant || node.has_interleaved_output_stride || specialized_back_c) &&
                    dims.pure_dims.back().extent_est >= 2 &&
                    dims.pure_dims.back().extent_est <= reg_unroll_cap &&
                    (node.has_interleaved_output_stride || specialized_back_c || gpu_cfg.coarsen_x > 1))) {
            inner_unroll_idx = static_cast<int>(dims.pure_dims.size()) - 1;
            spatial0 = 0;
        } else if (dims.pure_dims.size() >= 4 &&
                   !node.producers.empty() &&
                   !(gpu_cfg.rdom_strategy == RDomStrategy::RegisterAccum && node.is_output) &&
                   dims.pure_dims.back().extent_est >= 2 &&
                   dims.pure_dims.back().extent_est <= gtune.small_rvar_unroll_product_cap) {
            // Keep bounded trailing channel axis inside GPUThread whenever the leading 3D spatial
            // volume exists so per-cell 3D producers evaluate once per thread rather than per channel block.
            inner_serial_idx = static_cast<int>(dims.pure_dims.size()) - 1;
        }
    }

    if (inner_unroll_idx >= 0) {
        int c_ext = static_cast<int>(dims.pure_dims[inner_unroll_idx].extent_est);
        unrolled_tiny_outer = make_unique_var("pg_co", used_vars);
        unrolled_tiny_inner = make_unique_var("pg_ci", used_vars);
        st.splits.push_back({dims.pure_dims[inner_unroll_idx].var, unrolled_tiny_outer, unrolled_tiny_inner,
                             c_ext, TailStrategy::GuardWithIf, false});
        st.bindings.push_back({unrolled_tiny_inner, LoopAnnotation::Unroll, false});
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

    const bool is_contraction_epilogue =
        (gpu_cfg.rdom_strategy == RDomStrategy::RegisterAccum && !node.producers.empty());
    const int gpu_acc_cap = clamp_int(
        static_cast<int>(std::floor(gtune.register_accum_utilization_cap *
                                    (hw.gpu.max_registers_per_thread > 0 ?
                                         (std::min)(64, hw.gpu.max_registers_per_thread) :
                                         32))),
        2, 32);
    const int eff_coarsen_cap = is_contraction_epilogue ? gpu_acc_cap : reg_unroll_cap;
    const int cx = (gpu_cfg.coarsen_x > 1 && dx.extent_est >= bx * gpu_cfg.coarsen_x * 2) ?
                       (std::min)(gpu_cfg.coarsen_x, eff_coarsen_cap) :
                       1;
    const int cy = (gpu_cfg.coarsen_y > 1 && dy.extent_est >= by * gpu_cfg.coarsen_y * 2) ?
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
    std::string txi_var;
    std::string tyi_var;

    if (cx > 1) {
        std::string tx_full = make_unique_var("pg_txf", used_vars);
        txi_var = make_unique_var("pg_txi", used_vars);
        st.splits.push_back({dx.var, bx_var, tx_full, bx * cx, TailStrategy::GuardWithIf, false});
        st.splits.push_back({tx_full, tx_var, txi_var, cx, TailStrategy::GuardWithIf, false});
        const bool can_vec_gpu_store =
            (!is_contraction_epilogue && cy == 1 && (cx == 2 || cx == 4) &&
             gpu_cfg.lattice_level == DominanceLatticeLevel::AllRoot &&
             spatial0 == 0 && inner_unroll_idx < 0 && inner_serial_idx < 0 &&
             node.stages.size() == 1 && !node.has_interleaved_output_stride &&
             widest_output_type(node).bits() == 32 &&
             (dx.extent_est % (bx * cx)) == 0);
        st.bindings.push_back({txi_var, can_vec_gpu_store ? LoopAnnotation::Vectorize : LoopAnnotation::Unroll, false});
    } else {
        st.splits.push_back({dx.var, bx_var, tx_var, bx, TailStrategy::GuardWithIf, false});
    }

    if (cy > 1) {
        std::string ty_full = make_unique_var("pg_tyf", used_vars);
        tyi_var = make_unique_var("pg_tyi", used_vars);
        st.splits.push_back({dy.var, by_var, ty_full, by * cy, TailStrategy::GuardWithIf, false});
        st.splits.push_back({ty_full, ty_var, tyi_var, cy, TailStrategy::GuardWithIf, false});
        st.bindings.push_back({tyi_var, LoopAnnotation::Unroll, false});
    } else {
        st.splits.push_back({dy.var, by_var, ty_var, by, TailStrategy::GuardWithIf, false});
    }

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
    st.reorder_vars.push_back(bx_var);
    st.reorder_vars.push_back(by_var);
    for (const std::string &ev : extra_outer) {
        st.reorder_vars.push_back(ev);
    }

    const LoopAnnotation tx_ann =
        (gpu_cfg.use_gpu_lanes && bx == warp && target_supports_gpu_lanes(target, hw)) ?
            LoopAnnotation::GPULane :
            LoopAnnotation::GPUThread;
    st.bindings.push_back({tx_var, tx_ann, false});
    st.bindings.push_back({ty_var, LoopAnnotation::GPUThread, false});
    st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
    st.bindings.push_back({by_var, LoopAnnotation::GPUBlock, false});

    // GPU backends support at most 3 `gpu_blocks` dimensions; fuse extra outer dims beyond Z.
    if (extra_outer.size() == 1) {
        st.bindings.push_back({extra_outer[0], LoopAnnotation::GPUBlock, false});
    } else if (extra_outer.size() >= 2) {
        std::string cur = extra_outer[0];
        for (size_t i = 1; i < extra_outer.size(); ++i) {
            std::string fz = make_unique_var("pg_bz", used_vars);
            st.fuses.push_back({cur, extra_outer[i], fz});
            cur = fz;
        }
        st.bindings.push_back({cur, LoopAnnotation::GPUBlock, false});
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
                             int warp,
                             std::set<std::string> &used_vars) {
    int bx = clamp_int(gpu_cfg.bx, 2, max_threads);
    int by = clamp_int(gpu_cfg.by, 2, (std::max)(2, max_threads / bx));
    while (bx * by > max_threads && by > 2) {
        by /= 2;
    }

    if (dims.pure_dims.size() == 1) {
        const int b1 = clamp_int(bx * by, warp, (std::min)(max_threads, 256));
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
                                     const GrammarTuningConfig &gtune,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     int warp,
                                     std::set<std::string> &used_vars) {
    if (dims.pure_dims.size() < 2) {
        return;
    }

    // Law 2 (Loop Tiling & Vector Lane Law — Reuse-Axis Block-Register Initialization):
    // When `prefer_reuse_axis` maps `lane_idx >= 0` (e.g., `c` at dim 0 in `conv_layer(c, x, y, n)`
    // or dim 2 in `conv(x, y, c, n)`) to `GPULane`/`GPUThread`, match the consumer's `(cx, cy)`
    // spatial register tile and `warp` lane split.
    if (gpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
        node.preferred_reuse_lane_dim >= 0 &&
        dims.pure_dims.size() >= 3 &&
        static_cast<size_t>(node.preferred_reuse_lane_dim) < dims.pure_dims.size() &&
        compute_box_extents != nullptr &&
        static_cast<size_t>(node.preferred_reuse_lane_dim) < compute_box_extents->size() &&
        (*compute_box_extents)[node.preferred_reuse_lane_dim] >= warp) {
        const int lane_idx = node.preferred_reuse_lane_dim;
        int sp0 = -1;
        int sp1 = -1;
        for (int d = 0; d < static_cast<int>(dims.pure_dims.size()); ++d) {
            if (d == lane_idx) {
                continue;
            }
            if (sp0 < 0) {
                sp0 = d;
            } else if (sp1 < 0) {
                sp1 = d;
                break;
            }
        }
        const int cx = static_cast<int>((std::max)(int64_t{1}, (*compute_box_extents)[sp0]));
        const int cy = static_cast<int>((std::max)(int64_t{1}, (*compute_box_extents)[sp1]));

        std::string px_var = dims.pure_dims[sp0].var;
        std::string py_var = dims.pure_dims[sp1].var;
        std::string pxi_var;
        std::string pyi_var;
        if (cx > 1) {
            px_var = make_unique_var("pg_px", used_vars);
            pxi_var = make_unique_var("pg_pxi", used_vars);
            st.splits.push_back({dims.pure_dims[sp0].var, px_var, pxi_var, cx, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({pxi_var, LoopAnnotation::Unroll, false});
        }
        if (cy > 1) {
            py_var = make_unique_var("pg_py", used_vars);
            pyi_var = make_unique_var("pg_pyi", used_vars);
            st.splits.push_back({dims.pure_dims[sp1].var, py_var, pyi_var, cy, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({pyi_var, LoopAnnotation::Unroll, false});
        }

        std::string co_var = make_unique_var("pg_pco", used_vars);
        std::string tx_var = make_unique_var("pg_ptx", used_vars);
        st.splits.push_back({dims.pure_dims[lane_idx].var, co_var, tx_var, warp, TailStrategy::GuardWithIf, false});

        if (!pxi_var.empty()) {
            st.reorder_vars.push_back(pxi_var);
        }
        if (!pyi_var.empty()) {
            st.reorder_vars.push_back(pyi_var);
        }
        st.reorder_vars.push_back(tx_var);
        st.reorder_vars.push_back(px_var);
        st.reorder_vars.push_back(py_var);
        st.reorder_vars.push_back(co_var);
        for (int d = 0; d < static_cast<int>(dims.pure_dims.size()); ++d) {
            if (d == lane_idx || d == sp0 || d == sp1) {
                continue;
            }
            st.reorder_vars.push_back(dims.pure_dims[d].var);
        }

        const LoopAnnotation lane_ann =
            (gpu_cfg.use_gpu_lanes && target_supports_gpu_lanes(target, hw)) ?
                LoopAnnotation::GPULane :
                LoopAnnotation::GPUThread;
        st.bindings.push_back({tx_var, lane_ann, false});
        spec.tile_x = cx;
        spec.tile_y = cy;
        spec.unroll_factor = cx * cy;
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
        px_var = make_unique_var("pg_px", used_vars);
        pxi_var = make_unique_var("pg_pxi", used_vars);
        st.splits.push_back({dims.pure_dims[0].var, px_var, pxi_var, cx, TailStrategy::GuardWithIf, false});
        st.bindings.push_back({pxi_var, LoopAnnotation::Unroll, false});
    }
    if (cy > 1) {
        py_var = make_unique_var("pg_py", used_vars);
        pyi_var = make_unique_var("pg_pyi", used_vars);
        st.splits.push_back({dims.pure_dims[1].var, py_var, pyi_var, cy, TailStrategy::GuardWithIf, false});
        st.bindings.push_back({pyi_var, LoopAnnotation::Unroll, false});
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
            std::string uo = make_unique_var("pg_uo", used_vars);
            std::string ui = make_unique_var("pg_ui", used_vars);
            st.splits.push_back({dims.pure_dims[d].var, uo, ui, static_cast<int>(d_ext), TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ui, LoopAnnotation::Unroll, false});
            st.reorder_vars.push_back(ui);
            st.reorder_vars.push_back(uo);
        } else {
            st.reorder_vars.push_back(dims.pure_dims[d].var);
        }
    }
    st.reorder_vars.push_back(px_var);
    st.reorder_vars.push_back(py_var);

    const LoopAnnotation px_ann =
        (gpu_cfg.use_gpu_lanes && bx == warp && target_supports_gpu_lanes(target, hw)) ?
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
                                   const GrammarTuningConfig &gtune,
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
            std::string uo = make_unique_var("pg_uo", used_vars);
            std::string ui = make_unique_var("pg_ui", used_vars);
            st.splits.push_back({dims.pure_dims[d].var, uo, ui, f, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ui, LoopAnnotation::Unroll, false});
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
                                     const GrammarTuningConfig &gtune) {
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
                                                   const Target &target,
                                                   const HardwareProfile &hw,
                                                   const CPUCandidateConfig &cpu_cfg,
                                                   const GrammarTuningConfig &gtune,
                                                   const std::vector<int64_t> *compute_box_extents) {
    CPUVectorDims sel;
    const int natural_v = natural_vector_lanes(node, target, hw);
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
            if (i != vec_idx && dims.pure_dims[i].extent_est >= 2 &&
                dims.pure_dims[i].extent_est <= (std::max)(4, sel.reg_unroll_cap * 2) &&
                dims.pure_dims[i].extent_est * 4 <= dims.pure_dims[vec_idx].extent_est) {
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
                           const GrammarTuningConfig &gtune,
                           std::set<std::string> &used_vars) {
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

    const StageAnalysis *sa0 = find_stage_analysis(node, 0);
    const DimBound &vec_dim = dims.pure_dims[sel.vec_idx];
    const bool want_transpose_l1 = (cpu_cfg.transpose_tile_l1 || (sa0 && sa0->has_transposed_access)) &&
                                   y_idx >= 0 && sel.v_lanes >= 2;
    const int acc_reg_cap = clamp_int(
        static_cast<int>(std::floor(gtune.register_accum_utilization_cap *
                                    (std::max)(8, hw.simd.num_vector_registers))),
        2, 24);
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
        xo_var = make_unique_var("pg_xo", used_vars);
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
                TailStrategy t_out = select_tail_strategy(0, false, sel.vec_safe_ext, tx_blk, target, false, !node.is_output);
                st.splits.push_back({vec_dim.var, xo_var, xtile, tx_blk, t_out, false});
                TailStrategy t_in = select_tail_strategy(0, false, (std::min)(sel.vec_safe_ext, int64_t{tx_blk}),
                                                         sel.v_lanes, target, false, !node.is_output);
                st.splits.push_back({xtile, xti, xi_var, sel.v_lanes, t_in, false});
                st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
                xoi_var = xti;
            } else {
                TailStrategy tx = select_tail_strategy(0, false, sel.vec_safe_ext, sel.v_lanes, target, false, !node.is_output);
                st.splits.push_back({vec_dim.var, xo_var, xi_var, sel.v_lanes, tx, false});
                st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
            }
        } else if (ux > 1) {
            std::string xvec = make_unique_var("pg_xvec", used_vars);
            xoi_var = make_unique_var("pg_xoi", used_vars);
            TailStrategy t1 = select_tail_strategy(0, false, sel.vec_safe_ext, sel.v_lanes * ux, target, false, !node.is_output);
            st.splits.push_back({vec_dim.var, xo_var, xvec, sel.v_lanes * ux, t1, false});
            st.splits.push_back({xvec, xoi_var, xi_var, sel.v_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
            st.bindings.push_back({xoi_var, LoopAnnotation::Unroll, false});
        } else if (cpu_cfg.tile_x > sel.v_lanes &&
                   vec_dim.extent_est >= static_cast<int64_t>(cpu_cfg.tile_x) * 2) {
            const int align_x = std::lcm(sel.v_lanes, qx);
            const int tx_l2 = ((cpu_cfg.tile_x + align_x - 1) / align_x) * align_x;
            tx_outer_used = tx_l2;
            std::string xtile = make_unique_var("pg_xtile", used_vars);
            std::string xti = make_unique_var("pg_xti", used_vars);
            TailStrategy t_outer = select_tail_strategy(0, false, sel.vec_safe_ext, tx_l2, target, true, !node.is_output);
            st.splits.push_back({vec_dim.var, xo_var, xtile, tx_l2, t_outer, false});
            TailStrategy t2 = select_tail_strategy(0, false, (std::min)(sel.vec_safe_ext, int64_t{tx_l2}), sel.v_lanes, target, false, !node.is_output);
            st.splits.push_back({xtile, xti, xi_var, sel.v_lanes, t2, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
            xoi_var = xti;
        } else {
            const bool xo_becomes_par = (y_idx < 0 && node.estimated_root_points >= 256);
            TailStrategy tx = select_tail_strategy(0, false, sel.vec_safe_ext, sel.v_lanes, target, xo_becomes_par, !node.is_output);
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
            co_var = make_unique_var("pg_co", used_vars);
            ci_var = make_unique_var("pg_ci", used_vars);
            st.splits.push_back({dims.pure_dims[sel.sec_idx].var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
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
        int req_ty = (std::max)(1, cpu_cfg.tile_y);
        if (qy > 1 && req_ty > 1) {
            req_ty = ((req_ty + qy - 1) / qy) * qy;
        }
        if (req_ty >= 2 && dy.extent_est > req_ty) {
            ty_used = req_ty;
            yo_var = make_unique_var("pg_yo", used_vars);
            yi_var = make_unique_var("pg_yi", used_vars);
            const TailStrategy ty_tail =
                (cpu_cfg.unroll_y > 1 && dy.extent_est >= static_cast<int64_t>(ty_used) * 2) ?
                    select_tail_strategy(0, false, dy.extent_est, ty_used, target, false, !node.is_output) :
                    TailStrategy::GuardWithIf;
            st.splits.push_back({dy.var, yo_var, yi_var, ty_used, ty_tail, false});

            if (want_transpose_l1 && ty_used > sel.cache_line_elems) {
                std::string yoi = make_unique_var("pg_yoi", used_vars);
                yii_var = make_unique_var("pg_yii", used_vars);
                st.splits.push_back({yi_var, yoi, yii_var, sel.cache_line_elems, TailStrategy::GuardWithIf, false});
                yi_var = yoi;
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
                    std::string yio = make_unique_var("pg_yio", used_vars);
                    yii_var = make_unique_var("pg_yii", used_vars);
                    st.splits.push_back({yi_var, yio, yii_var, py, TailStrategy::GuardWithIf, false});
                    st.bindings.push_back({yii_var, LoopAnnotation::Unroll, false});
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
                        zo_var = make_unique_var("pg_zo", used_vars);
                        zi_var = make_unique_var("pg_zi", used_vars);
                        st.splits.push_back({dims.pure_dims[i].var, zo_var, zi_var, uz, TailStrategy::GuardWithIf, false});
                        st.bindings.push_back({zi_var, LoopAnnotation::Unroll, false});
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
    for (const std::string &od : outer_dims) {
        st.reorder_vars.push_back(od);
    }

    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    const int64_t total_est_ops = total_node_work_ops(node);
    const bool worthwhile_parallel = (eff_threads > 1) && (total_est_ops >= gtune.min_parallel_work_ops);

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
        xo_var = make_unique_var("pg_xo", used_vars);
        xi_var = make_unique_var("pg_xi", used_vars);
        const bool can_shift_nested = (!target.has_feature(Target::TSAN) &&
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
        co_var = make_unique_var("pg_co", used_vars);
        ci_var = make_unique_var("pg_ci", used_vars);
        st.splits.push_back({dims.pure_dims[sel.sec_idx].var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
        st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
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
            py_outer = make_unique_var("pg_pyo", used_vars);
            py_inner = make_unique_var("pg_pyi", used_vars);
            st.splits.push_back({dims.pure_dims[i].var, py_outer, py_inner, py, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({py_inner, LoopAnnotation::Unroll, false});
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

}  // namespace

void apply_rule2_canonical_tiling(FuncScheduleSpec &spec,
                                  const FuncNode &node,
                                  const TraceReport *trace,
                                  const Target &target,
                                  const HardwareProfile &hw,
                                  const CPUCandidateConfig &cpu_cfg,
                                  const GPUCandidateConfig &gpu_cfg,
                                  const GrammarTuningConfig &gtune,
                                  const std::vector<int64_t> *compute_box_extents) {
    spec.stages.clear();
    if (is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
        return;
    }

    if (num_func_stages(node) <= 0) {
        return;
    }

    if (target.has_gpu_feature()) {
        // Prevent PartitionLoops from splitting any GPU stage (ComputeRoot, GPUShared, or Register)
        // around boundary-clamp conditions before FuseGPUThreadLoops injects `gpu_thread_barrier()`,
        // which otherwise creates thread-divergent barriers and exponential NVPTX loop duplication.
        spec.never_partition_all = true;
    }

    const bool has_pure_def = !node.func.get_contents().defined() ?
                                  (!node.stages.empty() && node.stages[0].stage_index == 0) :
                                  node.func.has_pure_definition();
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

    if (target.has_gpu_feature()) {
        const bool portable_wg_cap = target.has_feature(Target::OpenCL) ||
                                     target.has_feature(Target::Vulkan) ||
                                     target.has_feature(Target::WebGPU);
        int max_threads = (std::max)(32, hw.gpu.max_threads_per_threadgroup > 0 ?
                                             hw.gpu.max_threads_per_threadgroup :
                                             gtune.portable_gpu_max_workgroup);
        if (portable_wg_cap) {
            max_threads = (std::min)(max_threads, gtune.portable_gpu_max_workgroup);
        }
        const int warp = (std::max)(16, hw.gpu.warp_or_simdgroup_width > 0 ?
                                            hw.gpu.warp_or_simdgroup_width :
                                            32);

        const bool is_reuse_block_reg =
            (spec.memory_type == MemoryType::Register &&
             gpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
             node.preferred_reuse_lane_dim >= 0 &&
             dims.pure_dims.size() >= 3 &&
             compute_box_extents != nullptr &&
             static_cast<size_t>(node.preferred_reuse_lane_dim) < compute_box_extents->size() &&
             (*compute_box_extents)[node.preferred_reuse_lane_dim] >= warp);
        const bool is_spatial_block_reg =
            (spec.memory_type == MemoryType::Register &&
             gpu_cfg.bx >= 2 && gpu_cfg.by >= 2 &&
             compute_box_extents != nullptr && compute_box_extents->size() >= 2 &&
             (*compute_box_extents)[0] >= gpu_cfg.bx &&
             (*compute_box_extents)[1] >= gpu_cfg.by);

        if (spec.placement == PlacementKind::ComputeRoot) {
            apply_gpu_root_tiling(spec, st, node, target, dims, hw, gpu_cfg, gtune, max_threads, warp, used_vars);
        } else if (spec.memory_type == MemoryType::GPUShared) {
            apply_gpu_shared_tiling(spec, st, dims, gpu_cfg, max_threads, warp, used_vars);
        } else if (is_reuse_block_reg || is_spatial_block_reg) {
            apply_gpu_block_register_tiling(
                spec, st, node, dims, compute_box_extents, gpu_cfg, gtune, target, hw, warp, used_vars);
        } else {
            apply_gpu_thread_local_tiling(spec, st, dims, compute_box_extents, gtune, used_vars);
        }
    } else {
        const CPUVectorDims sel = select_cpu_vector_and_secondary_dims(
            spec, node, dims, trace, target, hw, cpu_cfg, gtune, compute_box_extents);
        if (spec.placement == PlacementKind::ComputeRoot) {
            apply_cpu_root_tiling(spec, st, node, dims, sel, target, hw, cpu_cfg, gtune, used_vars);
        } else {
            apply_cpu_nested_tiling(
                spec, st, node, dims, sel, target, cpu_cfg, compute_box_extents, used_vars);
        }
    }

    if (!st.splits.empty() || !st.reorder_vars.empty() || !st.fuses.empty() || !st.bindings.empty()) {
        spec.stages.push_back(std::move(st));
    }

    if (spec.placement == PlacementKind::ComputeRoot && node.is_output) {
        populate_output_specializations(spec, node, gtune);
    }
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
