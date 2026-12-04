#include "RuleTiling.h"

#include <algorithm>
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
                                  const GrammarTuningConfig &gtune) {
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

            // Identify optional tiny channel dim (c in 2..4), either packed (dim 0) or planar (dim 2),
            // and unroll it innermost inside GPUThread loops to avoid hidden threadgroup barriers.
            int spatial0 = 0;
            int tiny_c_idx = -1;
            std::string unrolled_tiny_inner;
            std::string unrolled_tiny_outer;
            if (dims.pure_dims.size() >= 3 && dims.pure_dims[0].extent_est >= 2 &&
                dims.pure_dims[0].extent_est <= 4 && dims.pure_dims[1].extent_est >= 16) {
                tiny_c_idx = 0;
                spatial0 = 1;
            } else if (dims.pure_dims.size() == 3 && dims.pure_dims[2].extent_est >= 2 &&
                       dims.pure_dims[2].extent_est <= 4 && dims.pure_dims[0].extent_est >= 16 &&
                       dims.pure_dims[1].extent_est >= 16 &&
                       (node.prefers_interleaved_channels || gpu_cfg.coarsen_x > 1)) {
                tiny_c_idx = 2;
                spatial0 = 0;
            }
            if (tiny_c_idx >= 0) {
                int c_ext = static_cast<int>(dims.pure_dims[tiny_c_idx].extent_est);
                unrolled_tiny_outer = make_unique_var("pg_co", used_vars);
                unrolled_tiny_inner = make_unique_var("pg_ci", used_vars);
                st.splits.push_back({dims.pure_dims[tiny_c_idx].var, unrolled_tiny_outer, unrolled_tiny_inner,
                                     c_ext, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({unrolled_tiny_inner, LoopAnnotation::Unroll, false});
            }

            int remaining_pure = static_cast<int>(dims.pure_dims.size()) - (tiny_c_idx >= 0 ? 1 : 0);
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
                int cx = (gpu_cfg.coarsen_x > 1 && dx.extent_est >= threads_1d * gpu_cfg.coarsen_x * 2) ?
                             gpu_cfg.coarsen_x :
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
                             gpu_cfg.coarsen_x :
                             1;
                int cy = (gpu_cfg.coarsen_y > 1 && dy.extent_est >= by * gpu_cfg.coarsen_y * 2) ?
                             gpu_cfg.coarsen_y :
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
                    if (static_cast<int>(i) == tiny_c_idx) {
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

    // CPU Canonical Tiling.
    const int natural_v = natural_vector_lanes(node, target, hw);

    // Detect tiny channel dimension (extent 2..4) if present.
    int chan_idx = -1;
    if (dims.pure_dims.size() >= 3) {
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (dims.pure_dims[i].extent_est >= 2 && dims.pure_dims[i].extent_est <= 4) {
                chan_idx = i;
                break;
            }
        }
    }

    int vec_idx = 0;
    if (chan_idx == 0 && dims.pure_dims.size() >= 2 && dims.pure_dims[1].extent_est > dims.pure_dims[0].extent_est) {
        vec_idx = 1;
    }
    const DimBound &vec_dim = dims.pure_dims[vec_idx];
    const int64_t vec_safe_ext = min_safe_extent_for_dim(node, trace, vec_dim);
    const int desired_v = (cpu_cfg.vec_width_mult >= 2 &&
                           total_node_alu_ops(node) <= gtune.wide_vec_max_alu_ops &&
                           vec_dim.extent_est >= static_cast<int64_t>(natural_v) * 4) ?
                              (natural_v * 2) :
                              natural_v;
    const int v_lanes = effective_vector_lanes(desired_v, vec_dim.extent_est);

    if (spec.placement == PlacementKind::ComputeRoot) {
        // Pick spatial y dimension (first non-vec, non-tiny-channel dim if available, else remaining dim).
        int y_idx = -1;
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (i != vec_idx && i != chan_idx) {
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

        int ux = (cpu_cfg.unroll_x > 1 && v_lanes >= 2 &&
                  vec_dim.extent_est >= static_cast<int64_t>(v_lanes) * cpu_cfg.unroll_x * 2) ?
                     cpu_cfg.unroll_x :
                     1;

        std::string xo_var;
        std::string xi_var;
        std::string xoi_var;
        int tx_l2_used = 0;

        if (v_lanes >= 2) {
            xo_var = make_unique_var("pg_xo", used_vars);
            xi_var = make_unique_var("pg_xi", used_vars);
            if (ux > 1) {
                std::string xvec = make_unique_var("pg_xvec", used_vars);
                xoi_var = make_unique_var("pg_xoi", used_vars);
                TailStrategy t1 = select_tail_strategy(0, false, vec_safe_ext, v_lanes * ux, target, false, !node.is_output);
                st.splits.push_back({vec_dim.var, xo_var, xvec, v_lanes * ux, t1, false});
                st.splits.push_back({xvec, xoi_var, xi_var, v_lanes, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
                st.bindings.push_back({xoi_var, LoopAnnotation::Unroll, false});
            } else if (cpu_cfg.tile_2d_l2 && cpu_cfg.tx_mult >= 2 &&
                       vec_dim.extent_est >= static_cast<int64_t>(v_lanes) * cpu_cfg.tx_mult * 4) {
                // 2D L2 cache tile (used by deep sliding-window and checkpointed stencil chains).
                int tx_l2 = v_lanes * cpu_cfg.tx_mult * 8;
                tx_l2_used = tx_l2;
                std::string xtile = make_unique_var("pg_xtile", used_vars);
                std::string xti = make_unique_var("pg_xti", used_vars);
                TailStrategy t_outer = select_tail_strategy(0, false, vec_safe_ext, tx_l2, target, true, !node.is_output);
                st.splits.push_back({vec_dim.var, xo_var, xtile, tx_l2, t_outer, false});
                TailStrategy t2 = select_tail_strategy(0, false, (std::min)(vec_safe_ext, int64_t{tx_l2}), v_lanes, target, false, !node.is_output);
                st.splits.push_back({xtile, xti, xi_var, v_lanes, t2, false});
                st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
                xoi_var = xti;  // Serial intra-tile x loop.
            } else {
                const bool xo_becomes_par = (y_idx < 0 && node.estimated_root_points >= 256);
                TailStrategy tx = select_tail_strategy(0, false, vec_safe_ext, v_lanes, target, xo_becomes_par, !node.is_output);
                st.splits.push_back({vec_dim.var, xo_var, xi_var, v_lanes, tx, false});
                st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
            }
        } else {
            xo_var = vec_dim.var;
        }

        // Optional interleaved / unrolled small channel dimension:
        // - Packed layout (`chan_idx == 0`): always unroll `c` innermost so SIMD stays unit-stride and
        //   adjacent pixel channels are never split across concurrent threads (no false sharing).
        // - Planar layout (`chan_idx > 0`): unroll `c` inside only when `cpu_cfg.interleave_channels` is
        //   selected, so planar-outer-`c` (single-plane prefetch + `(c, yo)` parallel task fusion) is also explored.
        std::string co_var;
        std::string ci_var;
        std::string serial_inner_c;
        const bool do_interleave_c = (chan_idx >= 0 && chan_idx != y_idx &&
                                      (chan_idx == 0 || cpu_cfg.interleave_channels));
        if (do_interleave_c) {
            if (chan_idx == 0 || dims.pure_dims[chan_idx].is_constant) {
                int c_ext = static_cast<int>(dims.pure_dims[chan_idx].extent_est);
                co_var = make_unique_var("pg_co", used_vars);
                ci_var = make_unique_var("pg_ci", used_vars);
                st.splits.push_back({dims.pure_dims[chan_idx].var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
            } else {
                // Non-constant planar channel axis: place `c` inside `yi` (so shared 2D producers
                // compute once per scanline) without `GuardWithIf` split-unroll branch predicates!
                serial_inner_c = dims.pure_dims[chan_idx].var;
            }
        }

        // Spatial y strip/tile split.
        std::string yo_var;
        std::string yi_var;
        int ty_used = 1;
        bool yi_unrolled = false;
        if (y_idx >= 0) {
            const DimBound &dy = dims.pure_dims[y_idx];
            if (cpu_cfg.ty >= 2 && dy.extent_est > cpu_cfg.ty) {
                ty_used = cpu_cfg.ty;
                yo_var = make_unique_var("pg_yo", used_vars);
                yi_var = make_unique_var("pg_yi", used_vars);
                st.splits.push_back({dy.var, yo_var, yi_var, ty_used, TailStrategy::GuardWithIf, false});
                // Avoid vertical multi-row unrolling on memory-bound stages (creates competing prefetch streams).
                if (cpu_cfg.unroll_y && ty_used <= 4 && total_node_alu_ops(node) >= gtune.vertical_unroll_min_alu_ops) {
                    st.bindings.push_back({yi_var, LoopAnnotation::Unroll, false});
                    yi_unrolled = true;
                }
            } else {
                yo_var = dy.var;
            }
        }

        // Build reorder_vars from innermost to outermost.
        const bool fuse_xo_yo = cpu_cfg.tile_2d_l2 && !xo_var.empty() && !yo_var.empty();
        const bool micro_tiled = (cpu_cfg.tx_mult > 1 || ux > 1 || yi_unrolled) && !cpu_cfg.tile_2d_l2;

        if (!ci_var.empty() && chan_idx == 0) {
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
        if (!xoi_var.empty()) {
            st.reorder_vars.push_back(xoi_var);
        }
        if (!micro_tiled && !xo_var.empty() && !fuse_xo_yo && y_idx >= 0) {
            st.reorder_vars.push_back(xo_var);
        }
        if (!serial_inner_c.empty()) {
            st.reorder_vars.push_back(serial_inner_c);
        }
        if (!yi_var.empty()) {
            st.reorder_vars.push_back(yi_var);
        }
        if (micro_tiled && !xo_var.empty()) {
            st.reorder_vars.push_back(xo_var);
        }
        if (!co_var.empty()) {
            st.reorder_vars.push_back(co_var);
        }

        // Collect outer candidate dims (remaining unsplit dims + yo_var / xo_var).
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
            if (i == vec_idx || i == y_idx || (do_interleave_c && i == chan_idx)) {
                continue;
            }
            outer_dims.push_back(dims.pure_dims[i].var);
        }
        for (const std::string &od : outer_dims) {
            st.reorder_vars.push_back(od);
        }

        // Gate outer parallelization on total work (including RDom iterations!) so small pyramid
        // octaves / LUTs avoid 35-55 us OS thread-pool dispatch contention while RDom reductions
        // over compact 3D grids (`bilateral_grid`, `bgu`) still parallelize across all cores.
        const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
        const int64_t total_est_ops = total_node_work_ops(node);
        const bool worthwhile_parallel = (eff_threads > 1) &&
                                         (node.estimated_root_points >= gtune.min_parallel_points ||
                                          total_est_ops >= gtune.min_parallel_work_ops);

        if (worthwhile_parallel && !outer_dims.empty()) {
            int64_t outermost_tasks = 1;
            if (y_idx >= 0 && outer_dims.back() == yo_var) {
                outermost_tasks = (dims.pure_dims[y_idx].extent_est + ty_used - 1) / ty_used;
            } else {
                for (const DimBound &db : dims.pure_dims) {
                    if (db.var == outer_dims.back()) {
                        outermost_tasks = db.extent_est;
                        break;
                    }
                }
            }

            if ((fuse_xo_yo || (cpu_cfg.fuse_outer_parallel && outermost_tasks < 2 * eff_threads)) &&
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

        spec.tile_x = tx_l2_used > 0 ? tx_l2_used : (v_lanes * (std::max)(ux, cpu_cfg.tx_mult));
        spec.tile_y = ty_used;
        spec.unroll_factor = ux * (yi_unrolled ? ty_used : 1);
    } else {
        // ComputeAt or StoreAtComputeAt producer on CPU: vectorize inner dim, optionally unroll tiny channel, never Parallel.
        std::string xo_var;
        std::string xi_var;
        if (v_lanes >= 2) {
            xo_var = make_unique_var("pg_xo", used_vars);
            xi_var = make_unique_var("pg_xi", used_vars);
            TailStrategy tx = select_tail_strategy(0, false, vec_safe_ext, v_lanes, target, false, !node.is_output);
            st.splits.push_back({vec_dim.var, xo_var, xi_var, v_lanes, tx, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
        }

        std::string co_var;
        std::string ci_var;
        if (chan_idx >= 0 && (chan_idx == 0 || (cpu_cfg.interleave_channels && dims.pure_dims[chan_idx].is_constant))) {
            int c_ext = static_cast<int>(dims.pure_dims[chan_idx].extent_est);
            co_var = make_unique_var("pg_co", used_vars);
            ci_var = make_unique_var("pg_ci", used_vars);
            st.splits.push_back({dims.pure_dims[chan_idx].var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
        }

        if (!xi_var.empty() || !ci_var.empty()) {
            if (!ci_var.empty() && chan_idx == 0) {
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
                if (i == chan_idx && !ci_var.empty()) {
                    continue;
                }
                st.reorder_vars.push_back(dims.pure_dims[i].var);
            }
        }

        spec.tile_x = v_lanes;
        spec.tile_y = (spec.placement == PlacementKind::StoreAtComputeAt) ? 1 : (std::max)(1, cpu_cfg.ty);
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
