#include "synthesis/Tiling.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "synthesis/Synthesis.h"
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
            (cpu_cfg.lattice_level == FusionDepth::SlidingRing ||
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

bool has_all_static_bounds(const FuncNode &node) {
    if (node.root_bounds.empty() ||
        !std::all_of(node.root_bounds.begin(), node.root_bounds.end(),
                     [](const DimBound &db) { return db.is_constant; })) {
        return false;
    }
    for (const StageAnalysis &sa : node.stages) {
        for (const DimBound &rv : sa.rvars) {
            if (!rv.is_constant) {
                return false;
            }
        }
    }
    return true;
}

bool should_mark_outer_y_never_partition(const FuncNode &node) {
    if (!node.is_output && node.has_boundary_clamp_select) {
        return true;
    }
    return std::any_of(
        node.incoming_edges.begin(), node.incoming_edges.end(), [](const EdgeFootprint &ef) {
            return ef.stencil_span_per_dim.size() >= 2 && ef.stencil_span_per_dim[1] >= 2;
        });
}

void set_cpu_loop_partition_never(StageScheduleSpec &st, const std::string &var) {
    if (var.empty()) {
        return;
    }
    for (LoopBinding &lb : st.bindings) {
        if (lb.var == var) {
            if (lb.annotation != LoopAnnotation::Vectorize) {
                lb.partition = Partition::Never;
            }
            return;
        }
    }
    st.bindings.push_back(LoopBinding{var, LoopAnnotation::Serial, false, Partition::Never});
}

struct CPURootVecSplit {
    std::string xo_var;
    std::string xi_var;
    std::string xoi_var;
    int tx_outer_used = 0;
};

// Splits the primary SIMD axis (`sel.vec_idx`) into one of four shapes:
//   1. 2D L1 cache-line transpose block (`want_transpose_l1`)
//   2. Register-unrolled SIMD micro-strip (`ux > 1`)
//   3. L2-tiled outer block + inner SIMD vector (`cpu_cfg.tile_x > v_lanes`)
//   4. Simple outer loop + SIMD vector strip
CPURootVecSplit split_cpu_root_vector_axis(StageScheduleSpec &st,
                                           const FuncNode &node,
                                           const DimBound &vec_dim,
                                           const CPUVectorDims &sel,
                                           int y_idx,
                                           bool want_transpose_l1,
                                           int ux,
                                           int qx,
                                           const Target &target,
                                           const CPUCandidateConfig &cpu_cfg,
                                           std::set<std::string> &used_vars) {
    CPURootVecSplit res;
    if (sel.v_lanes < 2) {
        res.xo_var = vec_dim.var;
        return res;
    }

    res.xo_var = make_unique_var(kVecTileOuterPrefix, used_vars);
    res.xi_var = make_unique_var("pg_xi", used_vars);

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
            st.splits.push_back({vec_dim.var, res.xo_var, xtile, tx_blk, t_out, false});
            TailStrategy t_in = select_tail_strategy(0, false, (std::min)(sel.vec_safe_ext, int64_t{tx_blk}),
                                                     sel.v_lanes, target, false);
            st.splits.push_back({xtile, xti, res.xi_var, sel.v_lanes, t_in, false});
            st.bindings.push_back({res.xi_var, LoopAnnotation::Vectorize, false});
            res.xoi_var = xti;
        } else {
            TailStrategy tx = select_tail_strategy(0, false, sel.vec_safe_ext, sel.v_lanes, target, false);
            st.splits.push_back({vec_dim.var, res.xo_var, res.xi_var, sel.v_lanes, tx, false});
            st.bindings.push_back({res.xi_var, LoopAnnotation::Vectorize, false});
        }
    } else if (ux > 1) {
        std::string xvec = make_unique_var("pg_xvec", used_vars);
        res.xoi_var = make_unique_var("pg_xoi", used_vars);
        TailStrategy t1 = select_tail_strategy(0, false, sel.vec_safe_ext, sel.v_lanes * ux, target, false);
        st.splits.push_back({vec_dim.var, res.xo_var, xvec, sel.v_lanes * ux, t1, false});
        st.splits.push_back({xvec, res.xoi_var, res.xi_var, sel.v_lanes, TailStrategy::GuardWithIf, false});
        st.bindings.push_back({res.xi_var, LoopAnnotation::Vectorize, false});
        st.bindings.push_back({res.xoi_var, LoopAnnotation::Unroll, false});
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
        res.tx_outer_used = tx_l2;
        std::string xtile = make_unique_var("pg_xtile", used_vars);
        std::string xti = make_unique_var("pg_xti", used_vars);
        TailStrategy t_outer = select_tail_strategy(0, false, sel.vec_safe_ext, tx_l2, target, true);
        st.splits.push_back({vec_dim.var, res.xo_var, xtile, tx_l2, t_outer, false});
        TailStrategy t2 = select_tail_strategy(0, false, (std::min)(sel.vec_safe_ext, int64_t{tx_l2}),
                                               sel.v_lanes, target, false);
        st.splits.push_back({xtile, xti, res.xi_var, sel.v_lanes, t2, false});
        st.bindings.push_back({res.xi_var, LoopAnnotation::Vectorize, false});
        res.xoi_var = xti;
    } else {
        const bool xo_becomes_par = (y_idx < 0 && node.estimated_root_points >= 256);
        TailStrategy tx = select_tail_strategy(0, false, sel.vec_safe_ext, sel.v_lanes, target, xo_becomes_par);
        st.splits.push_back({vec_dim.var, res.xo_var, res.xi_var, sel.v_lanes, tx, false});
        st.bindings.push_back({res.xi_var, LoopAnnotation::Vectorize, false});
    }
    return res;
}

struct CPURootSecSplit {
    bool do_inner_sec = false;
    std::string co_var;
    std::string ci_var;
    std::string serial_inner_c;
};

// Always place `sec_idx` innermost when contiguous in memory (`sec_idx == 0`, interleaved output
// stride, or small specialized output channel) to constant-fold `mux(c, ...)` and prevent outer
// channel loops from triggering C*x recomputation of channel-independent producers.
CPURootSecSplit split_cpu_root_secondary_channel(StageScheduleSpec &st,
                                                 const FuncNode &node,
                                                 const StageDimsInfo &dims,
                                                 const CPUVectorDims &sel,
                                                 int y_idx,
                                                 const CPUCandidateConfig &cpu_cfg,
                                                 const GrammarConfig &gtune,
                                                 std::set<std::string> &used_vars) {
    CPURootSecSplit res;
    const bool specialized_output_sec =
        (node.is_output && dims.pure_dims.size() == 3 &&
         gtune.specialize_max_const_extent > 0 && sel.sec_idx >= 0 &&
         dims.pure_dims[sel.sec_idx].extent_est >= 2 &&
         dims.pure_dims[sel.sec_idx].extent_est <= gtune.specialize_max_const_extent);
    const bool force_inner_sec =
        (sel.sec_idx == 0 || node.has_interleaved_output_stride);
    res.do_inner_sec = (sel.sec_idx >= 0 && sel.sec_idx != y_idx &&
                        (force_inner_sec || cpu_cfg.inner_permute_non_stride1));
    if (!res.do_inner_sec) {
        return res;
    }

    const int c_ext = static_cast<int>(dims.pure_dims[sel.sec_idx].extent_est);
    const int c_unroll_cap = specialized_output_sec ?
                                 (std::max)(gtune.specialize_max_const_extent, sel.reg_unroll_cap) :
                                 sel.reg_unroll_cap;
    if ((force_inner_sec || dims.pure_dims[sel.sec_idx].is_constant || specialized_output_sec) &&
        c_ext <= c_unroll_cap) {
        std::tie(res.co_var, res.ci_var) =
            split_and_unroll(st, dims.pure_dims[sel.sec_idx].var, c_ext, "pg_co", "pg_ci", used_vars);
    } else {
        res.serial_inner_c = dims.pure_dims[sel.sec_idx].var;
    }
    return res;
}

struct CPURootYSplit {
    std::string yo_var;
    std::string yi_var;
    std::string yii_var;
    int ty_used = 1;
    bool yi_unrolled = false;
};

// Splits the spatial Y axis (`y_idx`) into outer tile rows (`yo_var`) and inner scanline rows
// (`yi_var`), applying L1 transpose vectorization, vertical register unrolling, or modular
// AST phase-period unrolling (`y % py`) when applicable.
CPURootYSplit split_cpu_root_y_axis(StageScheduleSpec &st,
                                    const FuncNode &node,
                                    const StageDimsInfo &dims,
                                    const CPUVectorDims &sel,
                                    int y_idx,
                                    int tx_outer_used,
                                    bool want_transpose_l1,
                                    bool do_inner_sec,
                                    int ux,
                                    int qy,
                                    int eff_unroll_cap,
                                    const Target &target,
                                    const HardwareProfile &hw,
                                    const CPUCandidateConfig &cpu_cfg,
                                    const GrammarConfig &gtune,
                                    std::set<std::string> &used_vars) {
    CPURootYSplit res;
    if (y_idx < 0) {
        return res;
    }

    const DimBound &dy = dims.pure_dims[y_idx];
    const int node_py = (y_idx < static_cast<int>(node.phase_period_per_dim.size())) ?
                            node.phase_period_per_dim[y_idx] :
                            1;
    const int eff_py = (std::max)(node_py, cpu_cfg.phase_y);
    int req_ty = choose_cpu_tile_rows(node, dims, sel, y_idx, tx_outer_used, want_transpose_l1, do_inner_sec,
                                      hw, cpu_cfg, gtune);
    if (qy > 1 && req_ty > 1) {
        req_ty = ((req_ty + qy - 1) / qy) * qy;
    }
    if (eff_py >= 2 && eff_py <= gtune.max_register_tile_dim && req_ty > 1 && (req_ty % eff_py) != 0) {
        req_ty = ((req_ty + eff_py - 1) / eff_py) * eff_py;
    }
    if (req_ty < 2 || dy.extent_est <= req_ty) {
        res.yo_var = dy.var;
        return res;
    }

    res.ty_used = req_ty;
    res.yo_var = make_unique_var("pg_yo", used_vars);
    res.yi_var = make_unique_var("pg_yi", used_vars);
    const TailStrategy ty_tail =
        (cpu_cfg.unroll_y > 1 && dy.extent_est >= static_cast<int64_t>(res.ty_used) * 2) ?
            select_tail_strategy(0, false, dy.extent_est, res.ty_used, target, false) :
            TailStrategy::GuardWithIf;
    st.splits.push_back({dy.var, res.yo_var, res.yi_var, res.ty_used, ty_tail, false});

    if (want_transpose_l1 && res.ty_used >= sel.v_lanes) {
        const int tr_k = clamp_int(sel.v_lanes, 2, 8);
        if (res.ty_used > tr_k) {
            std::string yoi = make_unique_var("pg_yoi", used_vars);
            res.yii_var = make_unique_var("pg_yii", used_vars);
            st.splits.push_back({res.yi_var, yoi, res.yii_var, tr_k, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({res.yii_var, LoopAnnotation::Vectorize, false});
            res.yi_var = yoi;
        } else {
            st.bindings.push_back({res.yi_var, LoopAnnotation::Vectorize, false});
        }
    } else if (!want_transpose_l1 && cpu_cfg.unroll_y > 1 &&
               res.ty_used <= (std::max)(1, eff_unroll_cap / ux)) {
        st.bindings.push_back({res.yi_var, LoopAnnotation::Unroll, false});
        res.yi_unrolled = true;
    } else if (!want_transpose_l1 && eff_py >= 2 && eff_py <= gtune.max_register_tile_dim &&
               dy.extent_est >= static_cast<int64_t>(res.ty_used) * 2 &&
               res.ty_used >= eff_py * 2 && (res.ty_used % eff_py) == 0 &&
               eff_py <= (std::max)(1, eff_unroll_cap / ux)) {
        // Extension 2: Unroll modular AST phase period `eff_py` (e.g. Bayer/deinterleave `y % 2`)
        // inside the scanline strip so Halide's `Simplify`/`Deinterleave` folds phase branches
        // and half-resolution sliding-window producers step cleanly by `eff_py` rows.
        std::string yio;
        std::tie(yio, res.yii_var) = split_and_unroll(st, res.yi_var, eff_py, "pg_yio", "pg_yii", used_vars);
        res.yi_var = yio;
    }
    return res;
}

struct CPURootZSplit {
    int z_unroll_idx = -1;
    std::string zo_var;
    std::string zi_var;
    int uz_used = 1;
};

// Optionally unrolls a third pure axis (`unroll_c`) within the remaining register budget.
CPURootZSplit split_cpu_root_z_unroll(StageScheduleSpec &st,
                                      const StageDimsInfo &dims,
                                      const CPUVectorDims &sel,
                                      int y_idx,
                                      bool want_transpose_l1,
                                      bool do_inner_sec,
                                      int ux,
                                      const CPURootYSplit &ys,
                                      int eff_unroll_cap,
                                      const CPUCandidateConfig &cpu_cfg,
                                      std::set<std::string> &used_vars) {
    CPURootZSplit res;
    if (want_transpose_l1 || cpu_cfg.unroll_c <= 1 || dims.pure_dims.size() < 3) {
        return res;
    }
    const int rem_z = (std::max)(1, eff_unroll_cap / (ux * (ys.yi_unrolled ? ys.ty_used : 1)));
    if (rem_z < 2) {
        return res;
    }
    for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
        if (i == sel.vec_idx || i == y_idx || (do_inner_sec && i == sel.sec_idx)) {
            continue;
        }
        if (dims.pure_dims[i].extent_est >= static_cast<int64_t>(cpu_cfg.unroll_c) * 2) {
            const int uz = (std::min)(cpu_cfg.unroll_c, rem_z);
            if (uz >= 2) {
                res.z_unroll_idx = i;
                res.uz_used = uz;
                std::tie(res.zo_var, res.zi_var) =
                    split_and_unroll(st, dims.pure_dims[i].var, uz, "pg_zo", "pg_zi", used_vars);
            }
            break;
        }
    }
    return res;
}

// Orders inner vectorized/unrolled loops and outer parallelizable tile dimensions, then fuses
// and parallelizes the outermost axes when stage work exceeds the hardware barrier payoff.
void reorder_and_parallelize_cpu_root(FuncScheduleSpec &spec,
                                      StageScheduleSpec &st,
                                      const FuncNode &node,
                                      const StageDimsInfo &dims,
                                      const CPUVectorDims &sel,
                                      int y_idx,
                                      bool want_transpose_l1,
                                      int ux,
                                      const CPURootVecSplit &vs,
                                      const CPURootSecSplit &ss,
                                      const CPURootYSplit &ys,
                                      const CPURootZSplit &zs,
                                      const Target &target,
                                      const HardwareProfile &hw,
                                      const CPUCandidateConfig &cpu_cfg,
                                      const GrammarConfig &gtune,
                                      std::set<std::string> &used_vars) {
    const DimBound &vec_dim = dims.pure_dims[sel.vec_idx];
    const bool fuse_xo_yo = (vs.tx_outer_used > 0) && !vs.xo_var.empty() && !ys.yo_var.empty();
    const bool micro_tiled =
        (want_transpose_l1 || ux > 1 || ys.yi_unrolled || zs.uz_used > 1) && (vs.tx_outer_used == 0);

    if (!ss.ci_var.empty() && (sel.sec_idx == 0 || node.has_interleaved_output_stride)) {
        st.reorder_vars.push_back(ss.ci_var);
        if (!ss.co_var.empty()) {
            st.reorder_vars.push_back(ss.co_var);
        }
        if (!vs.xi_var.empty()) {
            st.reorder_vars.push_back(vs.xi_var);
        }
    } else {
        if (!vs.xi_var.empty()) {
            st.reorder_vars.push_back(vs.xi_var);
        }
        if (!ss.ci_var.empty()) {
            st.reorder_vars.push_back(ss.ci_var);
        }
        if (!ss.co_var.empty()) {
            st.reorder_vars.push_back(ss.co_var);
        }
    }

    if (!ys.yii_var.empty()) {
        st.reorder_vars.push_back(ys.yii_var);
    } else if (want_transpose_l1 && !ys.yi_var.empty()) {
        st.reorder_vars.push_back(ys.yi_var);
    }

    if (!vs.xoi_var.empty()) {
        st.reorder_vars.push_back(vs.xoi_var);
    }
    if (!micro_tiled && !vs.xo_var.empty() && !fuse_xo_yo && y_idx >= 0) {
        st.reorder_vars.push_back(vs.xo_var);
    }
    if (!ss.serial_inner_c.empty()) {
        st.reorder_vars.push_back(ss.serial_inner_c);
    }
    const bool yi_outside_extra_4d =
        (fuse_xo_yo && !node.is_output && dims.pure_dims.size() >= 4 &&
         !node.has_slice_independent_pyramid && !ys.yi_unrolled && !want_transpose_l1 &&
         !ys.yi_var.empty());
    if (!ys.yi_var.empty() && !yi_outside_extra_4d && (!want_transpose_l1 || !ys.yii_var.empty())) {
        st.reorder_vars.push_back(ys.yi_var);
    }
    if (!zs.zi_var.empty()) {
        st.reorder_vars.push_back(zs.zi_var);
    }
    if (micro_tiled && !vs.xo_var.empty()) {
        st.reorder_vars.push_back(vs.xo_var);
    }

    std::vector<std::string> outer_dims;
    auto push_remaining_pure_dims = [&]() {
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (i == sel.vec_idx || i == y_idx || i == zs.z_unroll_idx ||
                (ss.do_inner_sec && i == sel.sec_idx)) {
                continue;
            }
            outer_dims.push_back(dims.pure_dims[i].var);
        }
    };

    if (fuse_xo_yo && !node.is_output && dims.pure_dims.size() >= 4 &&
        !node.has_slice_independent_pyramid) {
        // On 2D spatial tiles (`tx_outer_used > 0`), place extra channel/grid axes (`z, c`)
        // INSIDE `pg_yi` and `(xo_var, yo_var)` so `fuse(xo_var, yo_var, pg_par)` parallelizes the
        // 2D spatial tile grid and per-row 3D/4D producers (`cost`, `sum`, `histogram`) fuse at
        // `pg_yi` in `Stack`/L1 without per-tile heap allocations.
        if (!zs.zo_var.empty()) {
            outer_dims.push_back(zs.zo_var);
        }
        push_remaining_pure_dims();
        if (yi_outside_extra_4d) {
            outer_dims.push_back(ys.yi_var);
        }
        outer_dims.push_back(vs.xo_var);
        outer_dims.push_back(ys.yo_var);
    } else {
        if (fuse_xo_yo) {
            outer_dims.push_back(vs.xo_var);
        }
        if (!ys.yo_var.empty()) {
            outer_dims.push_back(ys.yo_var);
        } else if (!vs.xo_var.empty() && y_idx < 0) {
            outer_dims.push_back(vs.xo_var);
        }
        if (!zs.zo_var.empty()) {
            outer_dims.push_back(zs.zo_var);
        }
        push_remaining_pure_dims();
    }
    for (const std::string &od : outer_dims) {
        st.reorder_vars.push_back(od);
    }

    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    const int64_t stage_work_ops = estimate_stage_work_ops(node, dims, st.stage_index);
    const bool all_dims_constant = has_all_static_bounds(node);
    bool hw_costs_parallel_payoff = false;
    if (all_dims_constant && eff_threads > 1) {
        TuningConfig model_tuning;
        model_tuning.grammar = gtune;
        const HardwareModel hw_model = HardwareModel::from_profile(target, hw, model_tuning);
        hw_costs_parallel_payoff = hw_model.costs.parallel_payoff_positive(
            eff_threads, stage_work_ops, (std::max)(int64_t{0}, node.estimated_root_bytes) * 2);
    }
    const bool static_below_payoff =
        all_dims_constant &&
        !hw_costs_parallel_payoff &&
        stage_work_ops < gtune.min_parallel_work_ops &&
        node.estimated_root_bytes < 65536;
    if (static_below_payoff && is_directive_allowed(gtune, ScheduleDirective::NeverPartitionAll)) {
        spec.never_partition_all = true;
    }
    const bool worthwhile_parallel =
        (eff_threads > 1) && !static_below_payoff &&
        (stage_work_ops >= gtune.min_parallel_work_ops ||
         (all_dims_constant && hw_costs_parallel_payoff));
    if (!worthwhile_parallel || outer_dims.empty()) {
        return;
    }

    auto estimate_outer_var_tasks = [&](const std::string &v) -> int64_t {
        if (y_idx >= 0 && v == ys.yo_var) {
            return (dims.pure_dims[y_idx].extent_est + ys.ty_used - 1) / ys.ty_used;
        }
        if (v == vs.xo_var && vs.tx_outer_used > 0) {
            return (vec_dim.extent_est + vs.tx_outer_used - 1) / vs.tx_outer_used;
        }
        for (const DimBound &db : dims.pure_dims) {
            if (db.var == v) {
                return (std::max<int64_t>)(1, db.extent_est);
            }
        }
        return 1;
    };
    const int64_t outermost_tasks = estimate_outer_var_tasks(outer_dims.back());

    if ((fuse_xo_yo ||
         (cpu_cfg.fuse_outer_parallel &&
          static_cast<double>(outermost_tasks) < gtune.parallel_deficit_core_mult * eff_threads)) &&
        outer_dims.size() >= 2) {
        const std::string &v_inner_par = outer_dims[outer_dims.size() - 2];
        const std::string &v_outer_par = outer_dims[outer_dims.size() - 1];
        const int64_t two_dim_tasks = outermost_tasks * estimate_outer_var_tasks(v_inner_par);
        // When fusing the outermost two dims still leaves fewer tasks than hardware threads
        // (e.g. `z*c = 24 < 32` SMT threads on `bilateral_grid` `blury`), fuse a third outer
        // tiled axis (`pg_yo`) so all hardware threads stay busy.
        if (!fuse_xo_yo && outer_dims.size() >= 3 &&
            two_dim_tasks < static_cast<int64_t>(eff_threads) &&
            estimate_outer_var_tasks(outer_dims[outer_dims.size() - 3]) >= 2) {
            const std::string &v_third_par = outer_dims[outer_dims.size() - 3];
            std::string par0 = make_unique_var("pg_par", used_vars);
            std::string par_var = make_unique_var("pg_par", used_vars);
            st.fuses.push_back({v_inner_par, v_outer_par, par0});
            st.fuses.push_back({v_third_par, par0, par_var});
            st.bindings.push_back({par_var, LoopAnnotation::Parallel, false});
        } else {
            std::string par_var = make_unique_var("pg_par", used_vars);
            st.fuses.push_back({v_inner_par, v_outer_par, par_var});
            st.bindings.push_back({par_var, LoopAnnotation::Parallel, false});
        }
    } else if (outermost_tasks >= 2) {
        st.bindings.push_back({outer_dims.back(), LoopAnnotation::Parallel, false});
    }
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
    const int eff_unroll_cap = (cpu_cfg.lattice_level == FusionDepth::InnerSubtileComputeAt &&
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

    const CPURootVecSplit vs = split_cpu_root_vector_axis(
        st, node, vec_dim, sel, y_idx, want_transpose_l1, ux, qx, target, cpu_cfg, used_vars);
    const CPURootSecSplit ss = split_cpu_root_secondary_channel(
        st, node, dims, sel, y_idx, cpu_cfg, gtune, used_vars);
    const CPURootYSplit ys = split_cpu_root_y_axis(
        st, node, dims, sel, y_idx, vs.tx_outer_used, want_transpose_l1, ss.do_inner_sec,
        ux, qy, eff_unroll_cap, target, hw, cpu_cfg, gtune, used_vars);
    const CPURootZSplit zs = split_cpu_root_z_unroll(
        st, dims, sel, y_idx, want_transpose_l1, ss.do_inner_sec, ux, ys, eff_unroll_cap, cpu_cfg, used_vars);

    reorder_and_parallelize_cpu_root(
        spec, st, node, dims, sel, y_idx, want_transpose_l1, ux, vs, ss, ys, zs,
        target, hw, cpu_cfg, gtune, used_vars);

    if (y_idx >= 0 && !spec.never_partition_all &&
        is_directive_allowed(gtune, ScheduleDirective::Partition) &&
        should_mark_outer_y_never_partition(node)) {
        std::string eff_yo = ys.yo_var;
        for (const FuseDirective &fd : st.fuses) {
            if (fd.var1 == eff_yo || fd.var2 == eff_yo) {
                eff_yo = fd.fused_var;
            }
        }
        set_cpu_loop_partition_never(st, eff_yo);
        if (!ys.yi_var.empty() && !want_transpose_l1) {
            set_cpu_loop_partition_never(st, ys.yi_var);
        }
    }

    // Match internal 3D storage layout `(x, c, y)` to the inner-channel loop order `(x, c, y)` so
    // each row's channels are contiguous instead of striding across full image planes (avoiding
    // C-way TLB thrashing on `gPyramid` / `downsampled` pyramid levels).
    if (!node.is_output && !is_extern_func(node) && spec.storage_order.empty() &&
        ss.do_inner_sec && dims.pure_dims.size() == 3 &&
        sel.vec_idx == 0 && y_idx == 1 && sel.sec_idx == 2) {
        spec.storage_order = {dims.pure_dims[0].var, dims.pure_dims[2].var, dims.pure_dims[1].var};
    }

    spec.tile_x = vs.tx_outer_used > 0 ? vs.tx_outer_used : (sel.v_lanes * ux);
    spec.tile_y = ys.ty_used;
    spec.unroll_factor = ux * (ys.yi_unrolled ? ys.ty_used : 1) * zs.uz_used;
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
                             const GrammarConfig &gtune,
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
    if (sel.sec_idx >= 0) {
        const DimBound &sec_dim = dims.pure_dims[sel.sec_idx];
        const int64_t comp_sec_ext =
            (compute_box_extents && static_cast<size_t>(sel.sec_idx) < compute_box_extents->size() &&
             (*compute_box_extents)[static_cast<size_t>(sel.sec_idx)] > 0) ?
                (*compute_box_extents)[static_cast<size_t>(sel.sec_idx)] :
                sec_dim.extent_est;
        const bool small_channel_unroll =
            (dims.pure_dims.size() == 3 && gtune.specialize_max_const_extent > 0 &&
             comp_sec_ext >= 2 && comp_sec_ext == sec_dim.extent_est &&
             sec_dim.extent_est <= gtune.specialize_max_const_extent);
        if ((sel.sec_idx == 0 || small_channel_unroll ||
             (cpu_cfg.inner_permute_non_stride1 && sec_dim.is_constant && comp_sec_ext >= 2)) &&
            sec_dim.extent_est <= sel.reg_unroll_cap) {
            const int c_ext = static_cast<int>(sec_dim.extent_est);
            std::tie(co_var, ci_var) =
                split_and_unroll(st, sec_dim.var, c_ext, "pg_co", "pg_ci", used_vars);
        }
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

    if (dims.pure_dims.size() >= 2 && !spec.never_partition_all &&
        is_directive_allowed(gtune, ScheduleDirective::Partition) &&
        should_mark_outer_y_never_partition(node)) {
        const int y_idx = select_cpu_tile_y_dim(dims, sel);
        if (y_idx >= 0) {
            const std::string y_loop =
                (y_idx == phase_y_idx && !py_outer.empty()) ? py_outer : dims.pure_dims[y_idx].var;
            set_cpu_loop_partition_never(st, y_loop);
            if (y_idx == phase_y_idx && !py_inner.empty()) {
                set_cpu_loop_partition_never(st, py_inner);
            }
        }
    }

    spec.tile_x = sel.v_lanes;
    spec.tile_y = (spec.placement == PlacementKind::StoreAtComputeAt) ? 1 : (std::max)(1, cpu_cfg.tile_y);
    spec.unroll_factor = 1;
}

}  // namespace

void apply_cpu_canonical_tiling(FuncScheduleSpec &spec,
                                StageScheduleSpec &st,
                                const FuncNode &node,
                                const StageDimsInfo &dims,
                                const TraceReport *trace,
                                const Target &target,
                                const HardwareProfile &hw,
                                const CPUCandidateConfig &cpu_cfg,
                                const GrammarConfig &gtune,
                                const std::vector<int64_t> *compute_box_extents,
                                std::set<std::string> &used_vars) {
    // `TensorTiler` 3D channel-first CPU micro-kernel:
    if (cpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
        apply_cpu_nd_channel_first_tiling(
            spec, st, node, dims, /*is_update_stage=*/false,
            target, hw, cpu_cfg, gtune, used_vars, compute_box_extents)) {
        return;
    }
    CPUCandidateConfig eff_cpu_cfg = cpu_cfg;
    if (node.has_slice_independent_pyramid && spec.placement == PlacementKind::ComputeRoot) {
        // Keep spatial `(x, y)` unsplit inside outer `(z, c)` slice-parallel pyramid cones
        // so clamped downsampling/upsampling octaves fuse in L2 without `TrimNoOps` blowup.
        eff_cpu_cfg.tile_x = 0;
        eff_cpu_cfg.tile_y = static_cast<int>((std::min)(int64_t{4096}, dims.pure_dims.size() >= 2 ? dims.pure_dims[1].extent_est : int64_t{1}));
        eff_cpu_cfg.fuse_outer_parallel = true;
    }
    const CPUVectorDims sel = select_cpu_vector_and_secondary_dims(
        spec, node, dims, trace, hw, eff_cpu_cfg, gtune, compute_box_extents);
    if (spec.placement == PlacementKind::ComputeRoot) {
        apply_cpu_root_tiling(spec, st, node, dims, sel, target, hw, eff_cpu_cfg, gtune, used_vars);
    } else {
        apply_cpu_nested_tiling(
            spec, st, node, dims, sel, target, eff_cpu_cfg, gtune, compute_box_extents, used_vars);
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
