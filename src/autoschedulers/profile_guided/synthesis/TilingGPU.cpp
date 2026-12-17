#include "synthesis/Tiling.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "synthesis/Synthesis.h"
#include "synthesis/TensorTiler.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

struct GPURootInnerChannel {
    int spatial0 = 0;
    int inner_unroll_idx = -1;
    int inner_serial_idx = -1;
    std::string unrolled_tiny_inner;
    std::string unrolled_tiny_outer;
};

// Returns true when unrolling channel dim `c_idx` unlocks constant-folding (interleaved output
// stride, non-gather 2D->3D channel `mux(c, ...)`, or cross-channel stencils like a 3x3 color
// matrix). Uniform per-channel stages (e.g. tone-curve LUT or per-channel sharpen) do not need
// channel unrolling on top of spatial thread coarsening (`cx * cy >= 2`), avoiding register spills.
bool stage_needs_channel_unroll(const FuncNode &node, int c_idx) {
    if (node.has_interleaved_output_stride) {
        return true;
    }
    const size_t n_dims = node.root_bounds.size();
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (!ef.has_data_dependent_gather && !ef.relation.dims.empty() &&
            ef.relation.dims.size() < n_dims) {
            return true;
        }
        if (c_idx >= 0 && static_cast<size_t>(c_idx) < ef.stencil_span_per_dim.size() &&
            ef.stencil_span_per_dim[static_cast<size_t>(c_idx)] > 1) {
            return true;
        }
    }
    return false;
}

// Selects an optional small channel axis on 3D+ GPU root stages to unroll or serialize inside
// each thread so all pixel channels are evaluated together instead of launching redundant grids.
GPURootInnerChannel select_gpu_root_inner_channel(StageScheduleSpec &st,
                                                  const FuncNode &node,
                                                  const StageDimsInfo &dims,
                                                  const HardwareProfile &hw,
                                                  const GPUCandidateConfig &gpu_cfg,
                                                  const GrammarConfig &gtune,
                                                  int reg_unroll_cap,
                                                  std::set<std::string> &used_vars) {
    GPURootInnerChannel res;
    if (dims.pure_dims.size() >= 3) {
        const int max_c_unroll = (std::min)(gtune.specialize_max_const_extent > 0 ? gtune.specialize_max_const_extent : 4,
                                            reg_unroll_cap);
        const int64_t back_ext = dims.pure_dims.back().extent_est;
        const bool allow_back_c_ext =
            (dims.pure_dims.size() == 3) ? (back_ext >= 2 && back_ext <= max_c_unroll) :
                                           (back_ext >= 2 && back_ext <= 2);
        const bool specialized_back_c =
            ((node.is_output || dims.pure_dims[0].extent_est >= 16) &&
             gtune.specialize_max_const_extent > 0 && allow_back_c_ext);

        const int64_t bkx = (dims.pure_dims[0].extent_est + (std::max)(1, gpu_cfg.bx) - 1) / (std::max)(1, gpu_cfg.bx);
        const int64_t bky = (dims.pure_dims[1].extent_est + (std::max)(1, gpu_cfg.by) - 1) / (std::max)(1, gpu_cfg.by);
        const int64_t min_sm_blocks = static_cast<int64_t>(
            std::ceil(gtune.gpu_min_blocks_per_sm * (std::max)(1, hw.gpu.compute_units)));
        const bool enough_2d_blocks = (bkx * bky >= min_sm_blocks);
        const int coarsen_prod = (std::max)(1, gpu_cfg.coarsen_x) * (std::max)(1, gpu_cfg.coarsen_y);
        const int back_idx = static_cast<int>(dims.pure_dims.size()) - 1;

        if (dims.pure_dims[0].extent_est >= 2 &&
            dims.pure_dims[0].extent_est <= reg_unroll_cap &&
            dims.pure_dims[1].extent_est > dims.pure_dims[0].extent_est * 2) {
            res.inner_unroll_idx = 0;
            res.spatial0 = 1;
        } else if (((dims.pure_dims.back().is_constant || node.has_interleaved_output_stride || specialized_back_c) &&
                    back_ext >= 2 && back_ext <= reg_unroll_cap &&
                    (dims.pure_dims.size() == 3 || back_ext <= 2 || node.has_interleaved_output_stride) &&
                    (node.has_interleaved_output_stride || specialized_back_c || gpu_cfg.coarsen_x > 1))) {
            res.spatial0 = 0;
            if (coarsen_prod >= 2 && !stage_needs_channel_unroll(node, back_idx)) {
                res.inner_serial_idx = back_idx;
            } else {
                res.inner_unroll_idx = back_idx;
            }
        } else if ((dims.pure_dims.size() >= 4 || enough_2d_blocks) &&
                   !node.producers.empty() && !node.is_output &&
                   num_func_stages(node) == 1 &&
                   back_ext >= 2 && back_ext <= gtune.small_rvar_unroll_product_cap) {
            // Keep bounded trailing channel axis inside GPUThread whenever the leading spatial
            // grid already saturates the GPU so producers shared across channels evaluate once.
            res.inner_serial_idx = static_cast<int>(dims.pure_dims.size()) - 1;
        }
    }

    if (res.inner_unroll_idx >= 0) {
        const int c_ext = static_cast<int>(dims.pure_dims[res.inner_unroll_idx].extent_est);
        std::tie(res.unrolled_tiny_outer, res.unrolled_tiny_inner) =
            split_and_unroll(st, dims.pure_dims[res.inner_unroll_idx].var, c_ext, "pg_co", "pg_ci", used_vars);
    }
    return res;
}

// Schedules a 1D `ComputeRoot` GPU stage into a single `(GPUBlock, GPUThread)` CTA with optional
// thread coarsening (`coarsen_x`).
void apply_gpu_1d_root_tiling(FuncScheduleSpec &spec,
                              StageScheduleSpec &st,
                              const DimBound &dx,
                              const GPURootInnerChannel &ch,
                              const GPUCandidateConfig &gpu_cfg,
                              const GrammarConfig &gtune,
                              int max_threads,
                              int warp,
                              int reg_unroll_cap,
                              std::set<std::string> &used_vars) {
    int threads_1d = clamp_int(gpu_cfg.bx * gpu_cfg.by, warp,
                               (std::min)(max_threads, gtune.portable_gpu_max_workgroup));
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
        if (!ch.unrolled_tiny_inner.empty()) {
            st.reorder_vars.push_back(ch.unrolled_tiny_inner);
        }
        st.reorder_vars.push_back(txi_var);
    } else {
        st.splits.push_back({dx.var, bx_var, tx_var, threads_1d, TailStrategy::GuardWithIf, false});
        if (!ch.unrolled_tiny_inner.empty()) {
            st.reorder_vars.push_back(ch.unrolled_tiny_inner);
        }
    }
    st.reorder_vars.push_back(tx_var);
    st.reorder_vars.push_back(bx_var);
    st.bindings.push_back({tx_var, LoopAnnotation::GPUThread, false});
    st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});

    spec.tile_x = threads_1d * cx;
    spec.tile_y = 1;
    spec.unroll_factor = cx;
}

struct GPU2DBlockShape {
    int bx = 16;
    int by = 16;
    int cx = 1;
    int cy = 1;
    bool is_contraction_epilogue = false;
    bool scatter_consumer_root = false;
};

// Chooses workgroup dimensions `(bx, by)` and register-bounded thread coarsening `(cx, cy)`,
// shrinking the CTA down toward `warp` threads if needed to sustain `gpu_min_blocks_per_sm`
// occupancy across SMs.
GPU2DBlockShape choose_gpu_2d_cta_and_coarsening(const FuncNode &node,
                                                 const StageDimsInfo &dims,
                                                 const GPURootInnerChannel &ch,
                                                 const HardwareProfile &hw,
                                                 const GPUCandidateConfig &gpu_cfg,
                                                 const GrammarConfig &gtune,
                                                 int max_threads,
                                                 int warp,
                                                 int reg_unroll_cap) {
    const DimBound &dx = dims.pure_dims[ch.spatial0];
    const DimBound &dy = dims.pure_dims[ch.spatial0 + 1];

    GPU2DBlockShape s;
    s.bx = clamp_int(gpu_cfg.bx, 2, max_threads);
    s.by = clamp_int(gpu_cfg.by, 1, (std::max)(1, max_threads / s.bx));
    if (dx.extent_est > 0 && dx.extent_est < s.bx && dx.extent_est >= 2) {
        s.bx = next_power_of_two_int(dx.extent_est);
    }
    if (dy.extent_est > 0 && dy.extent_est < s.by && dy.extent_est >= 2) {
        s.by = next_power_of_two_int(dy.extent_est);
    }
    s.bx = (std::max)(2, s.bx);
    s.by = (std::max)(2, (std::min)(s.by, (std::max)(2, max_threads / s.bx)));
    while (s.bx * s.by > max_threads && s.by > 2) {
        s.by /= 2;
    }
    while (s.bx * s.by > max_threads && s.bx > 2) {
        s.bx /= 2;
    }

    s.scatter_consumer_root = (node.cut_reason == CutReason::ScatterConsumerRoot);
    if (s.scatter_consumer_root) {
        // Host a spatially-pure scatter producer (e.g. `histogram`) in `GPUShared` once per `(x, y)`
        // CTA by capping the CTA to <= 128 threads without `(cx, cy)` dilation.
        while (s.bx * s.by > 128 && s.by > 2) {
            s.by /= 2;
        }
        while (s.bx * s.by > 128 && s.bx > 2) {
            s.bx /= 2;
        }
    }

    s.is_contraction_epilogue =
        (gpu_cfg.rdom_strategy == RDomStrategy::RegisterAccum &&
         node.preferred_reuse_lane_dim >= 0 && !node.producers.empty());
    const int gpu_acc_cap = clamp_int(
        static_cast<int>(std::floor(0.75 *
                                    (hw.gpu.max_registers_per_thread > 0 ?
                                         (std::min)(96, hw.gpu.max_registers_per_thread) :
                                         64))),
        4, 64);
    const int base_coarsen_cap = s.is_contraction_epilogue ? gpu_acc_cap : reg_unroll_cap;
    const int c_unroll = (ch.inner_unroll_idx >= 0) ?
                             static_cast<int>((std::max)(int64_t{1}, dims.pure_dims[ch.inner_unroll_idx].extent_est)) :
                             1;
    const int capped_base = (c_unroll >= 4) ? (std::min)(8, base_coarsen_cap) : base_coarsen_cap;
    const int eff_coarsen_cap = (std::max)(1, capped_base / c_unroll);
    const int cx_max = s.is_contraction_epilogue ? eff_coarsen_cap : (std::min)(4, eff_coarsen_cap);
    s.cx = (!s.scatter_consumer_root && gpu_cfg.coarsen_x > 1 && dx.extent_est >= s.bx * gpu_cfg.coarsen_x * 2) ?
               (std::min)(gpu_cfg.coarsen_x, cx_max) :
               1;
    s.cy = (!s.scatter_consumer_root && gpu_cfg.coarsen_y > 1 && dy.extent_est >= s.by * gpu_cfg.coarsen_y * 2) ?
               (std::min)(gpu_cfg.coarsen_y, (std::max)(1, eff_coarsen_cap / s.cx)) :
               1;

    int64_t extra_block_est = 1;
    for (size_t i = static_cast<size_t>(ch.spatial0 + 2); i < dims.pure_dims.size(); ++i) {
        if (static_cast<int>(i) == ch.inner_unroll_idx || static_cast<int>(i) == ch.inner_serial_idx) {
            continue;
        }
        extra_block_est = (std::min)(int64_t{1} << 24,
                                     extra_block_est * (std::max)(int64_t{1}, dims.pure_dims[i].extent_est));
    }
    const int64_t min_sm_blocks = static_cast<int64_t>(
        std::ceil(gtune.gpu_min_blocks_per_sm * (std::max)(1, hw.gpu.compute_units)));
    auto est_total_blocks = [&]() -> int64_t {
        const int64_t bkx = (dx.extent_est + s.bx * s.cx - 1) / (std::max)(1, s.bx * s.cx);
        const int64_t bky = (dy.extent_est + s.by * s.cy - 1) / (std::max)(1, s.by * s.cy);
        return bkx * bky * extra_block_est;
    };
    while (est_total_blocks() < min_sm_blocks && s.bx * s.by > warp) {
        if (s.by >= 4 && s.bx * (s.by / 2) >= warp) {
            s.by /= 2;
        } else if (s.bx >= 4 && (s.bx / 2) * s.by >= warp) {
            s.bx /= 2;
        } else {
            break;
        }
    }
    return s;
}

// Schedules a 2D+ `ComputeRoot` GPU stage using the chosen CTA shape `(bx, by)` and coarsening
// `(cx, cy)`, ordering inner unrolled/vectorized loops before threads and blocks.
void apply_gpu_2d_root_tiling(FuncScheduleSpec &spec,
                              StageScheduleSpec &st,
                              const FuncNode &node,
                              const Target &target,
                              const StageDimsInfo &dims,
                              const GPURootInnerChannel &ch,
                              const GPU2DBlockShape &s,
                              const HardwareProfile &hw,
                              const GPUCandidateConfig &gpu_cfg,
                              int warp,
                              std::set<std::string> &used_vars) {
    const DimBound &dx = dims.pure_dims[ch.spatial0];
    const DimBound &dy = dims.pure_dims[ch.spatial0 + 1];

    std::string bx_var = make_unique_var("pg_bx", used_vars);
    std::string tx_var = make_unique_var("pg_tx", used_vars);
    std::string by_var = make_unique_var("pg_by", used_vars);
    std::string ty_var = make_unique_var("pg_ty", used_vars);
    const bool can_vec_gpu_store =
        ((s.cx == 2 || s.cx == 4) &&
         ((!s.is_contraction_epilogue && s.cy == 1 && gpu_cfg.lattice_level == FusionDepth::AllRoot) ||
          (s.is_contraction_epilogue && node.is_output && dx.is_constant)) &&
         ch.spatial0 == 0 && ch.inner_unroll_idx < 0 && ch.inner_serial_idx < 0 &&
         node.stages.size() == 1 && !node.has_interleaved_output_stride &&
         widest_output_type(node).bits() == 32 &&
         (dx.extent_est % (s.bx * s.cx)) == 0);
    const TailStrategy outer_tail =
        (gpu_cfg.allow_round_up_outer && !node.is_output && !node.is_structural_cut &&
         node.round_up_safe && node.stages.size() == 1 && st.stage_index == 0) ?
            TailStrategy::RoundUp :
            TailStrategy::GuardWithIf;
    const std::string txi_var = split_coarsened_thread_axis(
        st, dx.var, bx_var, tx_var, s.bx, s.cx, "pg_txf", "pg_txi", used_vars,
        can_vec_gpu_store ? LoopAnnotation::Vectorize : LoopAnnotation::Unroll, outer_tail);
    const std::string tyi_var = split_coarsened_thread_axis(
        st, dy.var, by_var, ty_var, s.by, s.cy, "pg_tyf", "pg_tyi", used_vars,
        LoopAnnotation::Unroll, outer_tail);

    if (!ch.unrolled_tiny_inner.empty()) {
        st.reorder_vars.push_back(ch.unrolled_tiny_inner);
    }
    if (ch.inner_serial_idx >= 0) {
        st.reorder_vars.push_back(dims.pure_dims[ch.inner_serial_idx].var);
    }
    if (!txi_var.empty()) {
        st.reorder_vars.push_back(txi_var);
    }
    if (!tyi_var.empty()) {
        st.reorder_vars.push_back(tyi_var);
    }

    std::vector<std::string> extra_outer;
    if (!ch.unrolled_tiny_outer.empty()) {
        extra_outer.push_back(ch.unrolled_tiny_outer);
    }
    for (size_t i = static_cast<size_t>(ch.spatial0 + 2); i < dims.pure_dims.size(); ++i) {
        if (static_cast<int>(i) == ch.inner_unroll_idx || static_cast<int>(i) == ch.inner_serial_idx) {
            continue;
        }
        extra_outer.push_back(dims.pure_dims[i].var);
    }

    st.reorder_vars.push_back(tx_var);
    st.reorder_vars.push_back(ty_var);
    if (s.scatter_consumer_root) {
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
        (gpu_cfg.use_gpu_lanes && s.bx == warp && HardwareCapabilities::gpu_lanes_supported(target, hw)) ?
            LoopAnnotation::GPULane :
            LoopAnnotation::GPUThread;
    st.bindings.push_back({tx_var, tx_ann, false});
    st.bindings.push_back({ty_var, LoopAnnotation::GPUThread, false});
    st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
    st.bindings.push_back({by_var, LoopAnnotation::GPUBlock, false});

    if (!s.scatter_consumer_root) {
        bind_extra_block_dims(st, extra_outer, used_vars);
    }

    spec.tile_x = s.bx * s.cx;
    spec.tile_y = s.by * s.cy;
    spec.unroll_factor = s.cx * s.cy;
}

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

    // `TensorTiler` 4-tier multi-warp reuse-matrix tiling on GPU:
    // Maps `preferred_reuse_lane_dim >= 0` (`extent >= 8`) plus spatial broadcast axes onto a
    // multi-warp CTA (`4-8` warps) with `(cx, cy)` per-thread register tiles.
    if (apply_gpu_multiwarp_tensor_tiling(
            spec, st, node, dims, /*is_root_stage=*/true, /*is_update_stage=*/false,
            nullptr, target, hw, gpu_cfg, gtune, used_vars)) {
        return;
    }

    const GPURootInnerChannel ch =
        select_gpu_root_inner_channel(st, node, dims, hw, gpu_cfg, gtune, reg_unroll_cap, used_vars);
    const int excluded_dims = (ch.inner_unroll_idx >= 0 ? 1 : 0) + (ch.inner_serial_idx >= 0 ? 1 : 0);
    const int remaining_pure = static_cast<int>(dims.pure_dims.size()) - excluded_dims;

    if (remaining_pure == 1) {
        apply_gpu_1d_root_tiling(
            spec, st, dims.pure_dims[ch.spatial0], ch, gpu_cfg, gtune, max_threads, warp, reg_unroll_cap, used_vars);
        return;
    }

    const GPU2DBlockShape shape = choose_gpu_2d_cta_and_coarsening(
        node, dims, ch, hw, gpu_cfg, gtune, max_threads, warp, reg_unroll_cap);
    apply_gpu_2d_root_tiling(
        spec, st, node, target, dims, ch, shape, hw, gpu_cfg, warp, used_vars);
}

struct GPUSharedWaveShape {
    int eff_bx = 16;
    int eff_by = 8;
    int cx = 1;
    int cy = 1;
    bool direct_1wave = false;
};

// Selects `(eff_bx, eff_by, cx, cy)` and whether the tile fits cleanly in 1 direct `gpu_threads`
// wave without crossing a warp boundary or breaking power-of-two CTA occupancy.
GPUSharedWaveShape choose_gpu_shared_wave_shape(const FuncNode &node,
                                                int spatial0,
                                                int64_t box_x,
                                                int64_t box_y,
                                                bool has_box,
                                                int bx,
                                                int by,
                                                const GPUCandidateConfig &gpu_cfg,
                                                const GrammarConfig &gtune,
                                                int max_threads,
                                                int warp) {
    GPUSharedWaveShape sh;
    sh.eff_bx = bx;
    sh.eff_by = by;
    const int req_cx = (std::max)(gpu_cfg.coarsen_x, (spatial0 == 0 ? node.align_quantum_x : 1));
    sh.cx = (req_cx >= 2 && req_cx <= gtune.max_register_tile_dim &&
             box_x >= static_cast<int64_t>(bx) * req_cx) ?
                req_cx :
                1;
    if (!has_box || box_x <= 0 || box_y <= 0) {
        return sh;
    }

    const int64_t need_tx = (box_x + sh.cx - 1) / sh.cx;
    int64_t need_ty = box_y;
    int cy = 1;
    if (need_ty > by + by / 2 && need_ty <= static_cast<int64_t>(by) * 3 &&
        gtune.max_register_tile_dim >= 2) {
        cy = 2;
        need_ty = (box_y + cy - 1) / cy;
    }
    const int safe_warp = (std::max)(1, warp);
    const bool is_halo_shrunk_cta = (safe_warp >= 16 && (bx % safe_warp) != 0 && bx != safe_warp / 2);
    const int64_t warp_ceil_bx = static_cast<int64_t>(((bx + safe_warp - 1) / safe_warp) * safe_warp);
    const int64_t max_tx = gpu_cfg.use_gpu_lanes ?
                               static_cast<int64_t>(bx) :
                               (is_halo_shrunk_cta ? warp_ceil_bx : static_cast<int64_t>(bx));
    const int64_t max_ty = is_halo_shrunk_cta ?
                               static_cast<int64_t>(by + (std::max)(2, by / 2)) :
                               static_cast<int64_t>(by);
    const int64_t wg_cap = (std::max)(bx * by, max_threads / 2);
    if (need_tx < 2 || need_ty < 2 || need_tx > max_tx || need_ty > max_ty || need_tx * need_ty > wg_cap) {
        return sh;
    }

    sh.eff_bx = static_cast<int>(need_tx);
    sh.eff_by = static_cast<int>(need_ty);
    sh.cy = cy;
    bool has_spatial_gather_or_resample = false;
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if ((ef.has_data_dependent_gather && ef.relation.dims.size() >= 2) ||
            ef.is_upsample || ef.is_downsample) {
            has_spatial_gather_or_resample = true;
            break;
        }
    }
    if (!gpu_cfg.use_gpu_lanes && node.stages.size() == 1 &&
        node.pyramid_octave == 0 && !node.has_boundary_clamp_select &&
        !has_spatial_gather_or_resample &&
        (need_tx + 2) * (need_ty + 2) <= max_threads) {
        sh.direct_1wave = true;
    }
    return sh;
}

struct GPUSharedAxisVars {
    std::string outer;
    std::string thread;
    std::string unroll;
};

// Splits one spatial axis of a `GPUShared` producer into `(outer, thread, unroll)` variables;
// `direct_1wave` omits `outer` so Halide binds `gpu_threads` directly with no outer tail loop.
GPUSharedAxisVars split_gpu_shared_axis(StageScheduleSpec &st,
                                        const std::string &var,
                                        int eff_b,
                                        int coarsen,
                                        bool direct_1wave,
                                        const char *p_out,
                                        const char *p_full,
                                        const char *p_in,
                                        const char *p_unroll,
                                        std::set<std::string> &used_vars) {
    GPUSharedAxisVars v;
    if (direct_1wave) {
        if (coarsen >= 2) {
            v.thread = make_unique_var(p_in, used_vars);
            v.unroll = make_unique_var(p_unroll, used_vars);
            st.splits.push_back({var, v.thread, v.unroll, coarsen, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({v.unroll, LoopAnnotation::Unroll, false});
        } else {
            v.thread = var;
        }
        return v;
    }
    v.outer = make_unique_var(p_out, used_vars);
    v.thread = make_unique_var(p_in, used_vars);
    if (coarsen >= 2) {
        const std::string full = make_unique_var(p_full, used_vars);
        v.unroll = make_unique_var(p_unroll, used_vars);
        st.splits.push_back({var, v.outer, full, eff_b * coarsen, TailStrategy::GuardWithIf, false});
        st.splits.push_back({full, v.thread, v.unroll, coarsen, TailStrategy::ShiftInwards, false});
        st.bindings.push_back({v.unroll, LoopAnnotation::Unroll, false});
    } else {
        st.splits.push_back({var, v.outer, v.thread, eff_b, TailStrategy::GuardWithIf, false});
    }
    return v;
}

// Cooperatively tiles a `GPUShared` producer stage across bounded `GPUThread` loops so
// `blockDim` stays within hardware workgroup limits while halo excess loops remain serial inside.
// Mutates `spec` (`tile_x`, `tile_y`, `unroll_factor`), `st`, and `used_vars`.
void apply_gpu_shared_tiling(FuncScheduleSpec &spec,
                             StageScheduleSpec &st,
                             const FuncNode &node,
                             const StageDimsInfo &dims,
                             const std::vector<int64_t> *compute_box_extents,
                             const GPUCandidateConfig &gpu_cfg,
                             const GrammarConfig &gtune,
                             int max_threads,
                             int warp,
                             std::set<std::string> &used_vars) {
    int bx = clamp_int(gpu_cfg.bx, 2, max_threads);
    int by = clamp_int(gpu_cfg.by, 2, (std::max)(2, max_threads / bx));
    while (bx * by > max_threads && by > 2) {
        by /= 2;
    }

    if (dims.pure_dims.size() == 1) {
        // Bound `thread_id_x` by `bx` (never `bx * by`) so a 1D `GPUShared` producer inside a 2D
        // `(bx, by)` CTA never inflates `(max_tid_x * max_tid_y)` past `max_threads_per_threadgroup`.
        const int b1 = clamp_int(bx, 2, (std::min)(max_threads, gtune.portable_gpu_max_workgroup));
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
    const int64_t box_x = (compute_box_extents && static_cast<size_t>(spatial0) < compute_box_extents->size()) ?
                              (*compute_box_extents)[static_cast<size_t>(spatial0)] :
                              dims.pure_dims[spatial0].extent_est;
    const int64_t box_y = (compute_box_extents && static_cast<size_t>(spatial0 + 1) < compute_box_extents->size()) ?
                              (*compute_box_extents)[static_cast<size_t>(spatial0 + 1)] :
                              dims.pure_dims[spatial0 + 1].extent_est;
    const GPUSharedWaveShape sh = choose_gpu_shared_wave_shape(
        node, spatial0, box_x, box_y, compute_box_extents != nullptr,
        bx, by, gpu_cfg, gtune, max_threads, warp);
    const GPUSharedAxisVars vx = split_gpu_shared_axis(
        st, dims.pure_dims[spatial0].var, sh.eff_bx, sh.cx, sh.direct_1wave,
        "pg_pxo", "pg_pxf", "pg_pxi", "pg_pxu", used_vars);
    const GPUSharedAxisVars vy = split_gpu_shared_axis(
        st, dims.pure_dims[spatial0 + 1].var, sh.eff_by, sh.cy, sh.direct_1wave,
        "pg_pyo", "pg_pyf", "pg_pyi", "pg_pyu", used_vars);

    // Unroll a small channel axis (e.g. RGB `c = 3` or Bayer `c = 4`) inside `GPUThread` when
    // uncoarsened or when channel unrolling unlocks `mux`/cross-channel constant-folding.
    int unroll_c_idx = -1;
    std::string co_var;
    std::string ci_var;
    if (dims.pure_dims.size() == 3 && gtune.specialize_max_const_extent > 0) {
        const int c_idx = (spatial0 == 1) ? 0 : 2;
        const int64_t c_ext = dims.pure_dims[c_idx].extent_est;
        const int64_t comp_c_ext =
            (compute_box_extents && static_cast<size_t>(c_idx) < compute_box_extents->size() &&
             (*compute_box_extents)[static_cast<size_t>(c_idx)] > 0) ?
                (*compute_box_extents)[static_cast<size_t>(c_idx)] :
                c_ext;
        if (comp_c_ext >= 2 && comp_c_ext == c_ext && c_ext <= gtune.specialize_max_const_extent &&
            (sh.cx * sh.cy <= 1 || stage_needs_channel_unroll(node, c_idx))) {
            unroll_c_idx = c_idx;
            std::tie(co_var, ci_var) = split_and_unroll(
                st, dims.pure_dims[c_idx].var, static_cast<int>(c_ext), "pg_co", "pg_ci", used_vars);
        }
    }

    // Serial per-thread halo and unrolled micro-tile loops sit inside `GPUThread` loops.
    if (!ci_var.empty()) {
        st.reorder_vars.push_back(ci_var);
        st.reorder_vars.push_back(co_var);
    }
    if (!vx.unroll.empty()) {
        st.reorder_vars.push_back(vx.unroll);
    }
    if (!vy.unroll.empty()) {
        st.reorder_vars.push_back(vy.unroll);
    }
    for (size_t i = 0; i < dims.pure_dims.size(); ++i) {
        if (static_cast<int>(i) != spatial0 && static_cast<int>(i) != spatial0 + 1 &&
            static_cast<int>(i) != unroll_c_idx) {
            st.reorder_vars.push_back(dims.pure_dims[i].var);
        }
    }
    if (!vx.outer.empty()) {
        st.reorder_vars.push_back(vx.outer);
    }
    if (!vy.outer.empty()) {
        st.reorder_vars.push_back(vy.outer);
    }
    st.reorder_vars.push_back(vx.thread);
    st.reorder_vars.push_back(vy.thread);

    st.bindings.push_back({vx.thread, LoopAnnotation::GPUThread, false});
    st.bindings.push_back({vy.thread, LoopAnnotation::GPUThread, false});
    spec.tile_x = sh.eff_bx * sh.cx;
    spec.tile_y = sh.eff_by * sh.cy;
    spec.unroll_factor =
        sh.cx * sh.cy * (!ci_var.empty() ? static_cast<int>(dims.pure_dims[unroll_c_idx].extent_est) : 1);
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

    // `TensorTiler` block-register multi-warp initialization:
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

}  // namespace

void apply_gpu_canonical_tiling(FuncScheduleSpec &spec,
                                StageScheduleSpec &st,
                                const FuncNode &node,
                                const StageDimsInfo &dims,
                                const Target &target,
                                const HardwareCapabilities &target_caps,
                                const HardwareProfile &hw,
                                const GPUCandidateConfig &gpu_cfg,
                                const GrammarConfig &gtune,
                                const std::vector<int64_t> *compute_box_extents,
                                std::set<std::string> &used_vars) {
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
        apply_gpu_shared_tiling(spec, st, node, dims, compute_box_extents, gpu_cfg, gtune, max_threads, warp, used_vars);
    } else if (is_reuse_block_reg || is_spatial_block_reg) {
        apply_gpu_block_register_tiling(
            spec, st, node, dims, compute_box_extents, gpu_cfg, gtune, target, hw, warp, used_vars);
    } else {
        apply_gpu_thread_local_tiling(spec, st, dims, compute_box_extents, gtune, used_vars);
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
