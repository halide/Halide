#include "RuleTiling.h"

#include <algorithm>
#include <numeric>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

// -----------------------------------------------------------------------------
// Rule 2: Canonical Tiling Grammar (Pure Stages)
// -----------------------------------------------------------------------------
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

    int n_stages = num_func_stages(node);
    if (n_stages <= 0) {
        return;
    }

    // Stage 0 pure schedule (if Func has a pure definition and it is not pure undef).
    const bool has_pure_def = !node.func.get_contents().defined() ?
                                  (!node.stages.empty() && node.stages[0].stage_index == 0) :
                                  node.func.has_pure_definition();

    if (!has_pure_def || is_pure_undef_stage(node, 0)) {
        return;
    }

    StageDimsInfo dims = extract_stage_dims(node, trace, 0);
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

        if (spec.placement == PlacementKind::ComputeRoot) {
            // Prevent PartitionLoops from splitting clamped stencil GPU kernels into 3 launches.
            spec.never_partition_all = true;

            const StageAnalysis *sa0 = find_stage_analysis(node, 0);
            const int reg_unroll_cap = max_live_ssa_unroll(node, 0, hw, /*is_gpu=*/true);

            // Discover stride-1 spatial axis d* and optional constant-extent inner loop fitting in registers.
            int spatial0 = 0;
            int inner_unroll_idx = -1;
            std::string unrolled_tiny_inner;
            std::string unrolled_tiny_outer;

            if (dims.pure_dims.size() >= 3) {
                if (dims.pure_dims[0].extent_est >= 2 &&
                    dims.pure_dims[0].extent_est <= reg_unroll_cap &&
                    dims.pure_dims[1].extent_est > dims.pure_dims[0].extent_est * 2) {
                    inner_unroll_idx = 0;
                    spatial0 = 1;
                } else if (dims.pure_dims.back().is_constant &&
                           dims.pure_dims.back().extent_est >= 2 &&
                           dims.pure_dims.back().extent_est <= reg_unroll_cap &&
                           (node.has_interleaved_output_stride || gpu_cfg.coarsen_x > 1)) {
                    inner_unroll_idx = static_cast<int>(dims.pure_dims.size()) - 1;
                    spatial0 = 0;
                }
            }
            (void)sa0;

            if (inner_unroll_idx >= 0) {
                int c_ext = static_cast<int>(dims.pure_dims[inner_unroll_idx].extent_est);
                unrolled_tiny_outer = make_unique_var("pg_co", used_vars);
                unrolled_tiny_inner = make_unique_var("pg_ci", used_vars);
                st.splits.push_back({dims.pure_dims[inner_unroll_idx].var, unrolled_tiny_outer, unrolled_tiny_inner,
                                     c_ext, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({unrolled_tiny_inner, LoopAnnotation::Unroll, false});
            }

            int remaining_pure = static_cast<int>(dims.pure_dims.size()) - (inner_unroll_idx >= 0 ? 1 : 0);
            if (remaining_pure == 1) {
                const DimBound &dx = dims.pure_dims[spatial0];
                int threads_1d = clamp_int(gpu_cfg.bx * gpu_cfg.by, warp, (std::min)(max_threads, 256));
                if (dx.extent_est > 0 && dx.extent_est < threads_1d) {
                    threads_1d = (std::max)(1, next_power_of_two_int(dx.extent_est));
                    threads_1d = (std::min)(threads_1d, max_threads);
                }
                if (threads_1d < 2) {
                    threads_1d = 2;
                }
                int cx_cap = (std::max)(1, reg_unroll_cap);
                int cx = (gpu_cfg.coarsen_x > 1 && dx.extent_est >= threads_1d * gpu_cfg.coarsen_x * 2) ?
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
            } else {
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

                int cx = (gpu_cfg.coarsen_x > 1 && dx.extent_est >= bx * gpu_cfg.coarsen_x * 2) ?
                             (std::min)(gpu_cfg.coarsen_x, reg_unroll_cap) :
                             1;
                int cy = (gpu_cfg.coarsen_y > 1 && dy.extent_est >= by * gpu_cfg.coarsen_y * 2) ?
                             (std::min)(gpu_cfg.coarsen_y, (std::max)(1, reg_unroll_cap / cx)) :
                             1;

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
                    st.splits.push_back({tx_full, txi_var, tx_var, bx, TailStrategy::GuardWithIf, false});
                    st.bindings.push_back({txi_var, LoopAnnotation::Unroll, false});
                } else {
                    st.splits.push_back({dx.var, bx_var, tx_var, bx, TailStrategy::GuardWithIf, false});
                }

                if (cy > 1) {
                    std::string ty_full = make_unique_var("pg_tyf", used_vars);
                    tyi_var = make_unique_var("pg_tyi", used_vars);
                    st.splits.push_back({dy.var, by_var, ty_full, by * cy, TailStrategy::GuardWithIf, false});
                    st.splits.push_back({ty_full, tyi_var, ty_var, by, TailStrategy::GuardWithIf, false});
                    st.bindings.push_back({tyi_var, LoopAnnotation::Unroll, false});
                } else {
                    st.splits.push_back({dy.var, by_var, ty_var, by, TailStrategy::GuardWithIf, false});
                }

                if (!unrolled_tiny_inner.empty()) {
                    st.reorder_vars.push_back(unrolled_tiny_inner);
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
                    if (static_cast<int>(i) == inner_unroll_idx) {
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

                st.bindings.push_back({tx_var, LoopAnnotation::GPUThread, false});
                st.bindings.push_back({ty_var, LoopAnnotation::GPUThread, false});
                st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
                st.bindings.push_back({by_var, LoopAnnotation::GPUBlock, false});

                // GPU supports at most 3 gpu_blocks loops: fuse extra outer dims if >= 2.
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
        } else if (spec.memory_type == MemoryType::GPUShared) {
            // Producer staged in GPUShared at consumer's innermost gpu_blocks loop:
            // stride across bounded GPUThread loops so blockDim never exceeds hardware limits.
            int bx = clamp_int(gpu_cfg.bx, 2, max_threads);
            int by = clamp_int(gpu_cfg.by, 2, (std::max)(2, max_threads / bx));
            while (bx * by > max_threads && by > 2) {
                by /= 2;
            }

            if (dims.pure_dims.size() == 1) {
                int b1 = clamp_int(bx * by, warp, (std::min)(max_threads, 256));
                std::string pxo = make_unique_var("pg_pxo", used_vars);
                std::string pxi = make_unique_var("pg_pxi", used_vars);
                st.splits.push_back({dims.pure_dims[0].var, pxo, pxi, b1, TailStrategy::GuardWithIf, false});
                st.reorder_vars = {pxo, pxi};
                st.bindings.push_back({pxi, LoopAnnotation::GPUThread, false});
                spec.tile_x = b1;
                spec.tile_y = 1;
            } else {
                int spatial0 = (dims.pure_dims.size() >= 3 && dims.pure_dims[0].extent_est <= 4) ? 1 : 0;
                std::string pxo = make_unique_var("pg_pxo", used_vars);
                std::string pxi = make_unique_var("pg_pxi", used_vars);
                std::string pyo = make_unique_var("pg_pyo", used_vars);
                std::string pyi = make_unique_var("pg_pyi", used_vars);
                st.splits.push_back({dims.pure_dims[spatial0].var, pxo, pxi, bx, TailStrategy::GuardWithIf, false});
                st.splits.push_back({dims.pure_dims[spatial0 + 1].var, pyo, pyi, by, TailStrategy::GuardWithIf, false});

                // Serial per-thread halo loops sit INSIDE GPUThread loops.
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
            }
            spec.unroll_factor = 1;
        } else {
            // Producer computed per GPUThread in registers/local memory: keep loops serial/unrolled.
            spec.tile_x = 1;
            spec.tile_y = 1;
            spec.unroll_factor = 1;
            if (!dims.pure_dims.empty() && dims.pure_dims[0].extent_est >= 2 && dims.pure_dims[0].extent_est <= 4) {
                int ext = static_cast<int>(dims.pure_dims[0].extent_est);
                std::string uo = make_unique_var("pg_uo", used_vars);
                std::string ui = make_unique_var("pg_ui", used_vars);
                st.splits.push_back({dims.pure_dims[0].var, uo, ui, ext, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({ui, LoopAnnotation::Unroll, false});
                spec.unroll_factor = ext;
            }
        }

        if (!st.splits.empty() || !st.reorder_vars.empty() || !st.bindings.empty()) {
            spec.stages.push_back(std::move(st));
        }
        return;
    }

    // CPU Algebraic Tiling: Symbolic Stride-1 Discovery, Rational q-Alignment, & Live-SSA Register Bounds.
    const int natural_v = natural_vector_lanes(node, target, hw);
    const StageAnalysis *sa0 = find_stage_analysis(node, 0);
    const FuncTraceSummary *ts = find_trace_summary(trace, node.name);
    const int reg_unroll_cap = max_live_ssa_unroll(node, 0, hw, /*is_gpu=*/false);
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const int cache_line_elems = (std::max)(natural_v, (hw.cache_hierarchy.cache_line_bytes > 0 ? hw.cache_hierarchy.cache_line_bytes : 64) / elem_bytes);

    // 1. Symbolic Stride-1 Axis Discovery (refined by empirical TraceLoads strides when present):
    //    Promote d* minimizing memory stride that has sufficient extent for SIMD vectorization,
    //    while identifying any sub-vector contiguous/bounded dimension (`sec_idx`) for inner permutation.
    int vec_idx = (sa0 && sa0->preferred_stride1_dim >= 0 &&
                   sa0->preferred_stride1_dim < static_cast<int>(dims.pure_dims.size())) ?
                      sa0->preferred_stride1_dim :
                      0;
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

    int sec_idx = -1;
    if (dims.pure_dims.size() >= 3) {
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (i != vec_idx && dims.pure_dims[i].extent_est >= 2 &&
                dims.pure_dims[i].extent_est <= (std::max)(4, reg_unroll_cap * 2) &&
                dims.pure_dims[i].extent_est * 4 <= dims.pure_dims[vec_idx].extent_est) {
                sec_idx = i;
                break;
            }
        }
    }

    const DimBound &vec_dim = dims.pure_dims[vec_idx];
    const int64_t vec_safe_ext = min_safe_extent_for_dim(node, trace, vec_dim);
    const int64_t comp_vec_ext = (compute_box_extents != nullptr &&
                                  static_cast<size_t>(vec_idx) < compute_box_extents->size()) ?
                                     (*compute_box_extents)[vec_idx] :
                                     (spec.placement == PlacementKind::ComputeRoot ? vec_dim.extent_est : int64_t{0});
    const int mult = clamp_int(cpu_cfg.vec_width_mult, 1, gtune.max_vector_multiple);
    const int requested_v = ((spec.placement == PlacementKind::ComputeRoot &&
                              vec_dim.extent_est >= static_cast<int64_t>(natural_v) * mult * 2) ||
                             (comp_vec_ext >= static_cast<int64_t>(natural_v) * mult * 2 &&
                              vec_safe_ext >= static_cast<int64_t>(natural_v) * mult * 2)) ?
                                (natural_v * mult) :
                                natural_v;
    const int v_lanes = effective_vector_lanes(requested_v, vec_dim.extent_est);

    if (spec.placement == PlacementKind::ComputeRoot) {
        // Select primary orthogonal spatial axis `y_idx`.
        int y_idx = -1;
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (i != vec_idx && i != sec_idx) {
                y_idx = i;
                break;
            }
        }
        if (y_idx < 0) {
            for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
                if (i != vec_idx) {
                    y_idx = i;
                    break;
                }
            }
        }

        const bool want_transpose_l1 = (cpu_cfg.transpose_tile_l1 || (sa0 && sa0->has_transposed_access)) &&
                                       y_idx >= 0 && v_lanes >= 2;
        const int ux = (!want_transpose_l1 && cpu_cfg.unroll_x > 1 && v_lanes >= 2 &&
                        vec_dim.extent_est >= static_cast<int64_t>(v_lanes) * cpu_cfg.unroll_x * 2) ?
                           (std::min)(cpu_cfg.unroll_x, reg_unroll_cap) :
                           1;

        const int qx = (vec_idx == 0) ? (std::max)(1, node.align_quantum_x) : 1;
        const int qy = (y_idx == 1) ? (std::max)(1, node.align_quantum_y) : 1;

        std::string xo_var;
        std::string xi_var;
        std::string xoi_var;
        int tx_outer_used = 0;

        if (v_lanes >= 2) {
            xo_var = make_unique_var("pg_xo", used_vars);
            xi_var = make_unique_var("pg_xi", used_vars);
            if (want_transpose_l1 && vec_dim.extent_est >= cache_line_elems * 2) {
                // 2D L1 cache-line block for crossed producer/consumer stride-1 axes (transpose).
                int tx_blk = (std::max)(v_lanes, cache_line_elems);
                if (qx > 1) {
                    tx_blk = ((tx_blk + qx - 1) / qx) * qx;
                }
                if (tx_blk > v_lanes && vec_dim.extent_est >= tx_blk * 2) {
                    std::string xtile = make_unique_var("pg_xtile", used_vars);
                    std::string xti = make_unique_var("pg_xti", used_vars);
                    TailStrategy t_out = select_tail_strategy(0, false, vec_safe_ext, tx_blk, target, false, !node.is_output);
                    st.splits.push_back({vec_dim.var, xo_var, xtile, tx_blk, t_out, false});
                    TailStrategy t_in = select_tail_strategy(0, false, (std::min)(vec_safe_ext, int64_t{tx_blk}),
                                                             v_lanes, target, false, !node.is_output);
                    st.splits.push_back({xtile, xti, xi_var, v_lanes, t_in, false});
                    st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
                    xoi_var = xti;
                } else {
                    TailStrategy tx = select_tail_strategy(0, false, vec_safe_ext, v_lanes, target, false, !node.is_output);
                    st.splits.push_back({vec_dim.var, xo_var, xi_var, v_lanes, tx, false});
                    st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
                }
            } else if (ux > 1) {
                std::string xvec = make_unique_var("pg_xvec", used_vars);
                xoi_var = make_unique_var("pg_xoi", used_vars);
                TailStrategy t1 = select_tail_strategy(0, false, vec_safe_ext, v_lanes * ux, target, false, !node.is_output);
                st.splits.push_back({vec_dim.var, xo_var, xvec, v_lanes * ux, t1, false});
                st.splits.push_back({xvec, xoi_var, xi_var, v_lanes, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
                st.bindings.push_back({xoi_var, LoopAnnotation::Unroll, false});
            } else if (cpu_cfg.tile_x > v_lanes &&
                       vec_dim.extent_est >= static_cast<int64_t>(cpu_cfg.tile_x) * 2) {
                // Explicit outer X-tile from F_outer(x), snapped to multiples of lcm(v_lanes, qx).
                int align_x = std::lcm(v_lanes, qx);
                int tx_l2 = ((cpu_cfg.tile_x + align_x - 1) / align_x) * align_x;
                tx_outer_used = tx_l2;
                std::string xtile = make_unique_var("pg_xtile", used_vars);
                std::string xti = make_unique_var("pg_xti", used_vars);
                TailStrategy t_outer = select_tail_strategy(0, false, vec_safe_ext, tx_l2, target, true, !node.is_output);
                st.splits.push_back({vec_dim.var, xo_var, xtile, tx_l2, t_outer, false});
                TailStrategy t2 = select_tail_strategy(0, false, (std::min)(vec_safe_ext, int64_t{tx_l2}), v_lanes, target, false, !node.is_output);
                st.splits.push_back({xtile, xti, xi_var, v_lanes, t2, false});
                st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
                xoi_var = xti;
            } else {
                const bool xo_becomes_par = (y_idx < 0 && node.estimated_root_points >= 256);
                TailStrategy tx = select_tail_strategy(0, false, vec_safe_ext, v_lanes, target, xo_becomes_par, !node.is_output);
                st.splits.push_back({vec_dim.var, xo_var, xi_var, v_lanes, tx, false});
                st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
            }
        } else {
            xo_var = vec_dim.var;
        }

        // Secondary bounded pure-axis permutation (`sec_idx`):
        // - Always bring `sec_idx` innermost when contiguous in memory (`sec_idx == 0` or `has_interleaved_output_stride`),
        //   preventing stride-C gathers/scatters and cache-line false sharing across threads.
        // - Otherwise include BOTH inner-to-tile (`cpu_cfg.inner_permute_non_stride1 == true`) and outer-to-tile
        //   (`false`) in the spanning set for `Target::Profile` to select empirically.
        std::string co_var;
        std::string ci_var;
        std::string serial_inner_c;
        const bool force_inner_sec = (sec_idx == 0 || node.has_interleaved_output_stride);
        const bool do_inner_sec = (sec_idx >= 0 && sec_idx != y_idx &&
                                   (force_inner_sec || cpu_cfg.inner_permute_non_stride1));
        if (do_inner_sec) {
            const int c_ext = static_cast<int>(dims.pure_dims[sec_idx].extent_est);
            if ((force_inner_sec || dims.pure_dims[sec_idx].is_constant) && c_ext <= reg_unroll_cap) {
                co_var = make_unique_var("pg_co", used_vars);
                ci_var = make_unique_var("pg_ci", used_vars);
                st.splits.push_back({dims.pure_dims[sec_idx].var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
            } else {
                // Non-constant or register-exceeding secondary axis: place as serial loop inside `yi`
                // without `GuardWithIf` split-unroll branch predicates.
                serial_inner_c = dims.pure_dims[sec_idx].var;
            }
        }

        // Orthogonal `y` strip/tile split, snapped to rational Jacobian denominator `qy`.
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
                st.splits.push_back({dy.var, yo_var, yi_var, ty_used, TailStrategy::GuardWithIf, false});

                if (want_transpose_l1 && ty_used > cache_line_elems) {
                    // Sub-tile `yi` by `cache_line_elems` so transposed reads stay L1-resident inside outer L2 strips.
                    std::string yoi = make_unique_var("pg_yoi", used_vars);
                    yii_var = make_unique_var("pg_yii", used_vars);
                    st.splits.push_back({yi_var, yoi, yii_var, cache_line_elems, TailStrategy::GuardWithIf, false});
                    yi_var = yoi;
                } else if (!want_transpose_l1 && cpu_cfg.unroll_y > 1 &&
                           ty_used <= (std::max)(1, reg_unroll_cap / ux)) {
                    st.bindings.push_back({yi_var, LoopAnnotation::Unroll, false});
                    yi_unrolled = true;
                }
            } else {
                yo_var = dy.var;
            }
        }

        // Assemble `reorder_vars` from innermost to outermost.
        const bool fuse_xo_yo = (tx_outer_used > 0) && !xo_var.empty() && !yo_var.empty();
        const bool micro_tiled = (want_transpose_l1 || ux > 1 || yi_unrolled) && (tx_outer_used == 0);

        if (!ci_var.empty() && (sec_idx == 0 || node.has_interleaved_output_stride)) {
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

        if (want_transpose_l1 && !yii_var.empty()) {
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
        if (micro_tiled && !xo_var.empty()) {
            st.reorder_vars.push_back(xo_var);
        }
        if (!co_var.empty()) {
            st.reorder_vars.push_back(co_var);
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
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (i == vec_idx || i == y_idx || (do_inner_sec && i == sec_idx)) {
                continue;
            }
            outer_dims.push_back(dims.pure_dims[i].var);
        }
        for (const std::string &od : outer_dims) {
            st.reorder_vars.push_back(od);
        }

        // Parallelize outermost independent axis when total work amortizes OS barrier latency.
        const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
        const int64_t total_est_ops = total_node_work_ops(node);
        const bool worthwhile_parallel = (eff_threads > 1) &&
                                         (total_est_ops >= gtune.min_parallel_work_ops);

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

        spec.tile_x = tx_outer_used > 0 ? tx_outer_used : (v_lanes * ux);
        spec.tile_y = ty_used;
        spec.unroll_factor = ux * (yi_unrolled ? ty_used : 1);
    } else {
        // Nested ComputeAt / StoreAtComputeAt producer on CPU:
        // When the exact `box_required` extent at `compute_at` satisfies `comp_vec_ext >= 2 * v_lanes`
        // (and `vec_safe_ext >= 2 * v_lanes`), `[min + W - V, min + W - 1]` is a strict subset of
        // `[min, min + W - 1]`, so `ShiftInwards` is 100% bounds-preserving and avoids masked-load
        // predication and `LoopPartitioning` IR blowup. Sub-vector or transposed slices (`W < 2*V`)
        // use `GuardWithIf`.
        std::string xo_var;
        std::string xi_var;
        if (v_lanes >= 2) {
            xo_var = make_unique_var("pg_xo", used_vars);
            xi_var = make_unique_var("pg_xi", used_vars);
            const bool can_shift_nested = (!target.has_feature(Target::TSAN) &&
                                           comp_vec_ext >= 2 * static_cast<int64_t>(v_lanes) &&
                                           vec_safe_ext >= 2 * static_cast<int64_t>(v_lanes));
            const TailStrategy nested_tail = can_shift_nested ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf;
            st.splits.push_back({vec_dim.var, xo_var, xi_var, v_lanes, nested_tail, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
        }

        std::string co_var;
        std::string ci_var;
        if (sec_idx >= 0 && (sec_idx == 0 || (cpu_cfg.inner_permute_non_stride1 && dims.pure_dims[sec_idx].is_constant)) &&
            dims.pure_dims[sec_idx].extent_est <= reg_unroll_cap) {
            int c_ext = static_cast<int>(dims.pure_dims[sec_idx].extent_est);
            co_var = make_unique_var("pg_co", used_vars);
            ci_var = make_unique_var("pg_ci", used_vars);
            st.splits.push_back({dims.pure_dims[sec_idx].var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
        }

        if (!xi_var.empty() || !ci_var.empty()) {
            if (!ci_var.empty() && sec_idx == 0) {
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
            if (!xo_var.empty()) {
                st.reorder_vars.push_back(xo_var);
            }
            if (!co_var.empty()) {
                st.reorder_vars.push_back(co_var);
            }
            for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
                if (i == vec_idx && !xi_var.empty()) {
                    continue;
                }
                if (i == sec_idx && !ci_var.empty()) {
                    continue;
                }
                st.reorder_vars.push_back(dims.pure_dims[i].var);
            }
        }

        spec.tile_x = v_lanes;
        spec.tile_y = (spec.placement == PlacementKind::StoreAtComputeAt) ? 1 : (std::max)(1, cpu_cfg.tile_y);
        spec.unroll_factor = 1;
    }

    if (!st.splits.empty() || !st.reorder_vars.empty() || !st.fuses.empty() || !st.bindings.empty()) {
        spec.stages.push_back(std::move(st));
    }
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
