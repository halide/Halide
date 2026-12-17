#include "synthesis/Reduction.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "synthesis/Synthesis.h"
#include "synthesis/TensorTiler.h"

#include <algorithm>
#include <cstdint>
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

// Returns true when outer pure-dimension tasks (after reserving SIMD lanes on `pure_dims[0]`
// for non-scatter updates) are insufficient to saturate `2 * eff_threads` CPU worker tasks.
bool has_cpu_parallelism_deficit(const StageDimsInfo &dims,
                                 bool is_scatter,
                                 int natural_v,
                                 int eff_threads) {
    int64_t outer_pure_tasks = 1;
    if (!dims.pure_dims.empty()) {
        if (is_scatter) {
            for (const DimBound &pd : dims.pure_dims) {
                outer_pure_tasks = (std::min)(int64_t{1} << 30,
                                              outer_pure_tasks * (std::max)(int64_t{1}, pd.extent_est));
            }
        } else {
            const int eff_v = effective_vector_lanes(natural_v, dims.pure_dims[0].extent_est);
            outer_pure_tasks = (dims.pure_dims[0].extent_est + eff_v - 1) / (std::max)(1, eff_v);
            for (size_t di = 1; di < dims.pure_dims.size(); ++di) {
                outer_pure_tasks = (std::min)(int64_t{1} << 30,
                                              outer_pure_tasks * (std::max)(int64_t{1}, dims.pure_dims[di].extent_est));
            }
        }
    } else {
        outer_pure_tasks = 0;
    }
    return outer_pure_tasks < 2 * static_cast<int64_t>(eff_threads);
}

// Returns true when `target`'s GPU backend supports hardware atomic updates on scalar type `t`.
// Inputs: `target`, `t`. Outputs: bool. Side effects: none.
// Schedules a CPU update stage that has no `RVar`s (e.g., boundary initialization or fixed-index
// algebraic updates) with stride-1 SIMD vectorization and outer parallelization.
// Mutates `st` and `used_vars`.
void apply_cpu_pure_update_stage(StageScheduleSpec &st,
                                 const FuncScheduleSpec &spec,
                                 const FuncNode &node,
                                 const StageDimsInfo &dims,
                                 const StageAnalysis *sa,
                                 const GrammarConfig &gtune,
                                 int natural_v,
                                 int eff_threads,
                                 std::set<std::string> &used_vars) {
    if (dims.pure_dims.empty()) {
        return;
    }

    size_t vec_dim_idx = (sa && sa->preferred_stride1_dim >= 0 &&
                          static_cast<size_t>(sa->preferred_stride1_dim) < dims.pure_dims.size() &&
                          dims.pure_dims[sa->preferred_stride1_dim].extent_est >= 4) ?
                             static_cast<size_t>(sa->preferred_stride1_dim) :
                             0;
    if (dims.pure_dims[vec_dim_idx].extent_est < 4) {
        for (size_t i = 0; i < dims.pure_dims.size(); ++i) {
            if (dims.pure_dims[i].extent_est >= 4) {
                vec_dim_idx = i;
                break;
            }
        }
    }

    const DimBound &dx = dims.pure_dims[vec_dim_idx];
    const int v_lanes = effective_vector_lanes(natural_v, dx.extent_est);
    std::string xo_var = dx.var;
    std::string xi_var;
    if (v_lanes >= 2) {
        xo_var = make_unique_var(kVecTileOuterPrefix, used_vars);
        xi_var = make_unique_var("pg_xi", used_vars);
        st.splits.push_back({dx.var, xo_var, xi_var, v_lanes, TailStrategy::GuardWithIf, false});
        st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
    }

    if (!xi_var.empty()) {
        st.reorder_vars.push_back(xi_var);
    }
    for (size_t i = 0; i < vec_dim_idx; ++i) {
        st.reorder_vars.push_back(dims.pure_dims[i].var);
    }
    st.reorder_vars.push_back(xo_var);

    std::vector<std::string> outer_pures;
    for (size_t i = vec_dim_idx + 1; i < dims.pure_dims.size(); ++i) {
        outer_pures.push_back(dims.pure_dims[i].var);
        st.reorder_vars.push_back(dims.pure_dims[i].var);
    }

    const bool is_root = (spec.placement == PlacementKind::ComputeRoot);
    const int64_t stage_ops = (std::max)(int64_t{1}, sa ? sa->ops.total_alu_ops() : int64_t{1});
    const int64_t stage_work = node.estimated_root_points * stage_ops;
    // Launching a parallel barrier on every stage of a many-stage Func (e.g. an unrolled
    // linear solve) hurts both compile time and runtime unless each stage has substantial work.
    const int n_stages = num_func_stages(node);
    const int64_t min_work = n_stages > 4 ?
                                 static_cast<int64_t>(gtune.min_parallel_work_ops) * static_cast<int64_t>(n_stages) :
                                 static_cast<int64_t>(gtune.min_parallel_work_ops);
    if (is_root && eff_threads > 1 && stage_work >= min_work) {
        if (outer_pures.size() >= 2 && dims.pure_dims.back().extent_est < 2 * eff_threads) {
            std::string par_var = make_unique_var("pg_par", used_vars);
            st.fuses.push_back({outer_pures[outer_pures.size() - 2], outer_pures.back(), par_var});
            st.bindings.push_back({par_var, LoopAnnotation::Parallel, false});
        } else if (!outer_pures.empty() && dims.pure_dims.back().extent_est >= 2) {
            st.bindings.push_back({outer_pures.back(), LoopAnnotation::Parallel, false});
        }
    }
}

// Schedules a non-associative sequential recurrence (e.g., causal/anti-causal IIR scan) on CPU,
// vectorizing the orthogonal pure axis inside the serial `RVar` loop with Little's-Law ILP
// unrolling (`ux` independent SIMD chains hiding FMA recurrence latency). Mutates `st` and `used_vars`.
void apply_cpu_sequential_recurrence_stage(StageScheduleSpec &st,
                                           const FuncScheduleSpec &spec,
                                           const FuncNode &node,
                                           const StageDimsInfo &dims,
                                           const CPUCandidateConfig &cpu_cfg,
                                           const HardwareProfile &hw,
                                           int natural_v,
                                           int eff_threads,
                                           std::set<std::string> &used_vars) {
    if (dims.pure_dims.empty()) {
        return;
    }

    const bool is_root = (spec.placement == PlacementKind::ComputeRoot);
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const int cl_bytes = hw.cache_hierarchy.cache_line_bytes > 0 ? hw.cache_hierarchy.cache_line_bytes : 64;
    const int cache_line_elems = (std::max)(natural_v, cl_bytes / elem_bytes);

    const DimBound &dx = dims.pure_dims[0];
    const int v_lanes = effective_vector_lanes(natural_v, dx.extent_est);
    std::string xo_var = dx.var;
    std::string xti_var;
    std::string xi_var;
    int strip_elems = v_lanes;

    if (v_lanes >= 2) {
        xo_var = make_unique_var(kVecTileOuterPrefix, used_vars);
        xi_var = make_unique_var("pg_xi", used_vars);
        // Align parallel/tiled `dx` strips to >= 2 cache lines (e.g., 32 floats = 128 B = 4 AVX2 vectors)
        // and unroll `xti_var` when `ux <= 4` so 4 independent SIMD chains overlap 4-cycle FMA latency!
        const int req_ux = cpu_cfg.unroll_x > 1 ? clamp_int(cpu_cfg.unroll_x, 2, 4) : 4;
        const int safe_cl_strip = (std::max)({v_lanes * req_ux, cache_line_elems * 2});
        const int64_t avail_aligned = (dx.extent_est / v_lanes) * v_lanes;
        const int eff_strip = static_cast<int>((std::min<int64_t>)(safe_cl_strip, avail_aligned));
        if (eff_strip >= v_lanes * 2) {
            strip_elems = eff_strip;
            // Keep at most 4 unrolled chains per strip; widen vector lanes when the strip holds
            // more than 4 native vectors (e.g. 128 B cache lines on Apple Silicon).
            const int chain_lanes = v_lanes * ((strip_elems / v_lanes + 3) / 4);
            std::string xblk = make_unique_var("pg_xblk", used_vars);
            xti_var = make_unique_var("pg_xti", used_vars);
            st.splits.push_back({dx.var, xo_var, xblk, strip_elems, TailStrategy::GuardWithIf, false});
            st.splits.push_back({xblk, xti_var, xi_var, chain_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
            st.bindings.push_back({xti_var, LoopAnnotation::Unroll, false});
        } else {
            st.splits.push_back({dx.var, xo_var, xi_var, v_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
        }
    }

    if (!xi_var.empty()) {
        st.reorder_vars.push_back(xi_var);
    }
    if (!xti_var.empty()) {
        st.reorder_vars.push_back(xti_var);
    }
    for (size_t ri_idx = 0; ri_idx < dims.rvars.size(); ++ri_idx) {
        const DimBound &rv = dims.rvars[ri_idx];
        if (ri_idx == 0 && rv.extent_est >= 32) {
            // Unroll 4 steps along the sequential scan axis so LLVM hoists 4 independent input
            // vector loads ahead of the loop-carried recurrence FMA chain.
            const auto [ro_scan, ri_scan] = split_and_unroll(st, rv.var, 4, "pg_rscan_o", "pg_rscan_i", used_vars, /*is_rvar=*/true);
            st.reorder_vars.push_back(ri_scan);
            st.reorder_vars.push_back(ro_scan);
        } else {
            st.reorder_vars.push_back(rv.var);
        }
    }
    st.reorder_vars.push_back(xo_var);
    for (size_t i = 1; i < dims.pure_dims.size(); ++i) {
        st.reorder_vars.push_back(dims.pure_dims[i].var);
    }

    if (is_root && eff_threads > 1) {
        const int64_t xo_tasks = (dx.extent_est + (std::max)(1, strip_elems) - 1) / (std::max)(1, strip_elems);
        if (dims.pure_dims.size() >= 2 && xo_tasks >= 2 &&
            dims.pure_dims.back().extent_est < 2 * eff_threads) {
            const std::string &v1 = st.reorder_vars[st.reorder_vars.size() - 2];
            const std::string &v2 = st.reorder_vars[st.reorder_vars.size() - 1];
            std::string par_var = make_unique_var("pg_par", used_vars);
            st.fuses.push_back({v1, v2, par_var});
            st.bindings.push_back({par_var, LoopAnnotation::Parallel, false});
        } else if (dims.pure_dims.size() >= 2 && dims.pure_dims.back().extent_est >= 2) {
            st.bindings.push_back({st.reorder_vars.back(), LoopAnnotation::Parallel, false});
        } else if (xo_tasks >= 2) {
            st.bindings.push_back({xo_var, LoopAnnotation::Parallel, false});
        }
    }
}

// Schedules a histogram/scatter CPU update stage using `.rfactor()`, `.atomic()`, or inner
// channel/bin permutation for shared-index CSE. Mutates `st` and `used_vars`.
void apply_cpu_scatter_update_stage(StageScheduleSpec &st,
                                    const FuncScheduleSpec &spec,
                                    const FuncNode &node,
                                    const StageDimsInfo &dims,
                                    const AssocCheckInfo &assoc,
                                    const CPUCandidateConfig &cpu_cfg,
                                    int eff_threads,
                                    int reg_unroll_cap,
                                    bool has_parallelism_deficit,
                                    std::set<std::string> &used_vars) {
    const bool is_root = (spec.placement == PlacementKind::ComputeRoot);
    const DimBound &outer_rv = dims.rvars.back();

    if (cpu_cfg.rdom_strategy == RDomStrategy::RFactorParallel &&
        is_root && has_parallelism_deficit &&
        assoc.associative && assoc.all_binary_self_update &&
        outer_rv.extent_est >= 16) {
        const int num_slices = clamp_int(cpu_cfg.rfactor_split, 2, 16);
        const int chunk = clamp_int(
            static_cast<int>((outer_rv.extent_est + num_slices - 1) / num_slices),
            2, static_cast<int>(outer_rv.extent_est));
        enable_rfactor(st, outer_rv.var, chunk, /*vectorize_intermediate=*/false, used_vars);
        if (!dims.pure_dims.empty() && eff_threads > 1 && dims.pure_dims.back().extent_est >= 4) {
            st.bindings.push_back({dims.pure_dims.back().var, LoopAnnotation::Parallel, false});
        }
        return;
    }

    if (cpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel &&
        is_root && (dims.pure_dims.empty() || has_parallelism_deficit) && eff_threads > 1 &&
        assoc.associative && assoc.commutative && !assoc.lhs_self_referential &&
        outer_rv.extent_est >= 64) {
        st.use_atomic = true;
        const int chunk = clamp_int(static_cast<int>(outer_rv.extent_est / (eff_threads * 4)), 16, 256);
        std::string ro = make_unique_var("pg_ro", used_vars);
        std::string ri = make_unique_var("pg_ri", used_vars);
        st.splits.push_back({outer_rv.var, ro, ri, chunk, TailStrategy::GuardWithIf, true});
        for (size_t i = 0; i + 1 < dims.rvars.size(); ++i) {
            st.reorder_vars.push_back(dims.rvars[i].var);
        }
        for (const DimBound &pd : dims.pure_dims) {
            st.reorder_vars.push_back(pd.var);
        }
        st.reorder_vars.push_back(ri);
        st.reorder_vars.push_back(ro);
        st.bindings.push_back({ro, LoopAnnotation::Parallel, true});
        return;
    }

    // Permute bounded pure axes inside `RVar`s so shared coordinate/input loads CSE across bins/channels.
    int inner_p = -1;
    for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
        if (dims.pure_dims[i].extent_est >= 2 &&
            (dims.pure_dims[i].extent_est <= reg_unroll_cap ||
             (cpu_cfg.inner_permute_non_stride1 && dims.pure_dims[i].extent_est <= 32 &&
              dims.pure_dims.size() >= 2))) {
            inner_p = i;
            break;
        }
    }

    std::string co_var;
    if (inner_p >= 0) {
        const int p_ext = static_cast<int>(dims.pure_dims[inner_p].extent_est);
        if (p_ext <= reg_unroll_cap) {
            std::string ci_var;
            std::tie(co_var, ci_var) = split_and_unroll(st, dims.pure_dims[inner_p].var, p_ext, "pg_co", "pg_ci", used_vars);
            st.reorder_vars.push_back(ci_var);
        } else {
            st.reorder_vars.push_back(dims.pure_dims[inner_p].var);
        }
    }

    for (const DimBound &rv : dims.rvars) {
        st.reorder_vars.push_back(rv.var);
    }
    if (!co_var.empty()) {
        st.reorder_vars.push_back(co_var);
    }

    std::vector<std::string> outer_pures;
    for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
        if (i != inner_p) {
            outer_pures.push_back(dims.pure_dims[i].var);
            st.reorder_vars.push_back(dims.pure_dims[i].var);
        }
    }

    if (is_root && eff_threads > 1 && !outer_pures.empty()) {
        int64_t outermost_ext = 1;
        for (const DimBound &pd : dims.pure_dims) {
            if (pd.var == outer_pures.back()) {
                outermost_ext = pd.extent_est;
                break;
            }
        }
        const std::string stride1_var = !node.root_bounds.empty() ? node.root_bounds[0].var : std::string();
        const bool inner_is_unsplit_stride1 = (outer_pures.size() >= 2 &&
                                               outer_pures[outer_pures.size() - 2] == stride1_var);
        if (outer_pures.size() >= 2 &&
            cpu_cfg.fuse_outer_parallel &&
            !inner_is_unsplit_stride1 &&
            outermost_ext < 2 * static_cast<int64_t>(eff_threads)) {
            std::string par_var = make_unique_var("pg_par", used_vars);
            st.fuses.push_back({outer_pures[outer_pures.size() - 2], outer_pures.back(), par_var});
            st.bindings.push_back({par_var, LoopAnnotation::Parallel, false});
        } else {
            st.bindings.push_back({outer_pures.back(), LoopAnnotation::Parallel, false});
        }
    }
}

// Schedules an associative CPU reduction stage via parallelism-deficit `.rfactor()`,
// 2D/3D register-blocked SIMD accumulators (`(ux, uy, uc)` bounded by `register_accum_utilization_cap`),
// and optional outer `RVar` / `ro` scoping for producer tile fusion.
// Mutates `st` and `used_vars`, and `spec`'s tile fields when a TensorTiler micro-kernel applies.
// Attempts `.rfactor()` parallelization over the largest associative RVar when outer pure
// dimensions lack enough tasks to saturate CPU threads. Returns true if applied.
bool try_schedule_cpu_rfactor_reduction(StageScheduleSpec &st,
                                        const StageDimsInfo &dims,
                                        const AssocCheckInfo &assoc,
                                        const CPUCandidateConfig &cpu_cfg,
                                        bool is_root,
                                        int natural_v,
                                        int eff_threads,
                                        bool has_parallelism_deficit,
                                        std::set<std::string> &used_vars) {
    size_t best_rf_idx = dims.rvars.size() - 1;
    if (assoc.commutative) {
        for (size_t ri = 0; ri < dims.rvars.size(); ++ri) {
            if (dims.rvars[ri].extent_est > dims.rvars[best_rf_idx].extent_est) {
                best_rf_idx = ri;
            }
        }
    }
    const DimBound &target_rv = dims.rvars[best_rf_idx];
    const bool can_rfactor = assoc.associative && assoc.all_binary_self_update &&
                             target_rv.extent_est >= 8 && has_parallelism_deficit;
    if (!(cpu_cfg.rdom_strategy == RDomStrategy::RFactorParallel && is_root && can_rfactor)) {
        return false;
    }

    const bool vec_intm = dims.pure_dims.empty();
    int chunk = 2;
    if (vec_intm) {
        const int slices = clamp_int(cpu_cfg.rfactor_split > 1 ? cpu_cfg.rfactor_split : natural_v,
                                     2, static_cast<int>((std::min)(target_rv.extent_est, int64_t{32})));
        chunk = clamp_int(
            static_cast<int>((target_rv.extent_est + slices - 1) / slices),
            1, static_cast<int>(target_rv.extent_est));
        if (chunk < 2 && target_rv.extent_est >= 4) {
            chunk = 2;
        }
    } else {
        const int slices = clamp_int(cpu_cfg.rfactor_split > 1 ? cpu_cfg.rfactor_split : eff_threads, 2, 32);
        chunk = clamp_int(
            static_cast<int>((target_rv.extent_est + slices - 1) / slices),
            2, static_cast<int>(target_rv.extent_est));
    }

    enable_rfactor(st, target_rv.var, chunk, /*vectorize_intermediate=*/vec_intm, used_vars);

    if (!dims.pure_dims.empty()) {
        const DimBound &dx = dims.pure_dims[0];
        const int v_lanes = effective_vector_lanes(natural_v, dx.extent_est);
        if (v_lanes >= 2) {
            std::string xo = make_unique_var(kVecTileOuterPrefix, used_vars);
            std::string xi = make_unique_var("pg_xi", used_vars);
            st.splits.push_back({dx.var, xo, xi, v_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({xi, LoopAnnotation::Vectorize, false});
            if (dims.pure_dims.size() == 1 && eff_threads > 1 && dx.extent_est >= v_lanes * 2) {
                st.bindings.push_back({xo, LoopAnnotation::Parallel, false});
            }
        }
        if (dims.pure_dims.size() >= 2 && eff_threads > 1 && dims.pure_dims.back().extent_est >= 2) {
            st.bindings.push_back({dims.pure_dims.back().var, LoopAnnotation::Parallel, false});
        }
    }
    return true;
}

struct CPUReductionAxes {
    size_t vec_dim_idx = 0;
    int y_dim_idx = -1;
    int z_dim_idx = -1;
};

// Extension 1 (Operand Reuse-Matrix Axis Selection on CPU):
// Selects `sa->reuse_lane_dim` as the SIMD vector axis when `prefer_reuse_axis` is active and
// storage order matches (`!node.is_output || reuse_lane_dim == 0`), pairing it with
// `sa->broadcast_partner_dims` for outer-product `(uy, uc)` register blocking.
CPUReductionAxes select_cpu_reduction_pure_axes(const FuncNode &node,
                                                const StageDimsInfo &dims,
                                                const StageAnalysis *sa,
                                                const CPUCandidateConfig &cpu_cfg,
                                                const GrammarConfig &gtune,
                                                int natural_v) {
    CPUReductionAxes ax;
    if (cpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis && sa &&
        sa->reuse_lane_dim >= 0 &&
        static_cast<size_t>(sa->reuse_lane_dim) < dims.pure_dims.size() &&
        dims.pure_dims[sa->reuse_lane_dim].extent_est >= natural_v &&
        (!node.is_output || sa->reuse_lane_dim == 0)) {
        ax.vec_dim_idx = static_cast<size_t>(sa->reuse_lane_dim);
    }

    if (ax.vec_dim_idx != 0 && sa && !sa->broadcast_partner_dims.empty()) {
        for (int pd : sa->broadcast_partner_dims) {
            if (pd >= 0 && static_cast<size_t>(pd) < dims.pure_dims.size() &&
                static_cast<size_t>(pd) != ax.vec_dim_idx) {
                if (ax.y_dim_idx < 0) {
                    ax.y_dim_idx = pd;
                } else if (ax.z_dim_idx < 0) {
                    ax.z_dim_idx = pd;
                    break;
                }
            }
        }
    }
    for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
        if (static_cast<size_t>(i) == ax.vec_dim_idx || i == ax.y_dim_idx || i == ax.z_dim_idx) {
            continue;
        }
        if (ax.y_dim_idx < 0) {
            ax.y_dim_idx = i;
        } else if (ax.z_dim_idx < 0) {
            ax.z_dim_idx = i;
            break;
        }
    }
    return ax;
}

struct CPUReductionPureSplits {
    int v_lanes = 1;
    int ux = 1;
    int uy_used = 1;
    bool use_outer_2d_tile_x = false;
    bool yi_is_unrolled = false;
    bool has_split_dim2 = false;
    std::string xo_var;
    std::string xti_var;
    std::string xi_var;
    std::string xoi_var;
    std::string yo_var;
    std::string yi_var;
    std::string co_var;
    std::string ci_var;
};

// Splits the chosen pure `(vec, y, z)` axes for SIMD vectorization, optional L2 2D outer tiling,
// and register-bounded `(ux, uy, uc)` FMA accumulator unrolling.
CPUReductionPureSplits split_cpu_reduction_pure_axes(StageScheduleSpec &st,
                                                     const FuncNode &node,
                                                     const StageDimsInfo &dims,
                                                     const StageAnalysis *sa,
                                                     const CPUReductionAxes &ax,
                                                     bool is_root,
                                                     bool expose_outer_rvar,
                                                     int natural_v,
                                                     int max_acc_regs,
                                                     const CPUCandidateConfig &cpu_cfg,
                                                     const GrammarConfig &gtune,
                                                     std::set<std::string> &used_vars) {
    CPUReductionPureSplits ps;
    const DimBound &dx = dims.pure_dims[ax.vec_dim_idx];
    const int narrow_mult = compute_cpu_narrow_simd_mult(node, sa, max_acc_regs, gtune);
    const int req_v_mult = clamp_int((std::max)(cpu_cfg.vec_width_mult, narrow_mult), 1, gtune.max_vector_multiple);
    const int base_v = (dx.extent_est >= static_cast<int64_t>(natural_v) * req_v_mult) ?
                           (natural_v * req_v_mult) :
                           natural_v;
    ps.v_lanes = effective_vector_lanes(base_v, dx.extent_est);
    ps.ux = (cpu_cfg.unroll_x > 1 && ps.v_lanes >= 2 &&
             dx.extent_est >= static_cast<int64_t>(ps.v_lanes) * cpu_cfg.unroll_x) ?
                (std::min)(cpu_cfg.unroll_x, max_acc_regs) :
                1;

    ps.xo_var = dx.var;
    ps.use_outer_2d_tile_x =
        (is_root && expose_outer_rvar && cpu_cfg.tile_x > ps.v_lanes * ps.ux &&
         dx.extent_est >= static_cast<int64_t>(cpu_cfg.tile_x) * 2);

    if (ps.v_lanes >= 2) {
        ps.xo_var = make_unique_var(kVecTileOuterPrefix, used_vars);
        ps.xi_var = make_unique_var("pg_xi", used_vars);
        if (ps.use_outer_2d_tile_x) {
            const int tx_l2 = ((cpu_cfg.tile_x + ps.v_lanes - 1) / ps.v_lanes) * ps.v_lanes;
            std::string xtile = make_unique_var("pg_xtile", used_vars);
            ps.xti_var = make_unique_var("pg_xti", used_vars);
            st.splits.push_back({dx.var, ps.xo_var, xtile, tx_l2, TailStrategy::GuardWithIf, false});
            st.splits.push_back({xtile, ps.xti_var, ps.xi_var, ps.v_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ps.xi_var, LoopAnnotation::Vectorize, false});
        } else if (ps.ux > 1) {
            std::string xvec = make_unique_var("pg_xvec", used_vars);
            ps.xoi_var = make_unique_var("pg_xoi", used_vars);
            st.splits.push_back({dx.var, ps.xo_var, xvec, ps.v_lanes * ps.ux, TailStrategy::GuardWithIf, false});
            st.splits.push_back({xvec, ps.xoi_var, ps.xi_var, ps.v_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ps.xi_var, LoopAnnotation::Vectorize, false});
            st.bindings.push_back({ps.xoi_var, LoopAnnotation::Unroll, false});
        } else {
            st.splits.push_back({dx.var, ps.xo_var, ps.xi_var, ps.v_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ps.xi_var, LoopAnnotation::Vectorize, false});
        }
    }

    const int rem_acc_y = (std::max)(1, max_acc_regs / ps.ux);
    if (ax.y_dim_idx >= 0) {
        const DimBound &dy = dims.pure_dims[ax.y_dim_idx];
        if (is_root && cpu_cfg.tile_y >= 2 && dy.extent_est > cpu_cfg.tile_y) {
            ps.yo_var = make_unique_var("pg_yo", used_vars);
            ps.yi_var = make_unique_var("pg_yi", used_vars);
            st.splits.push_back({dy.var, ps.yo_var, ps.yi_var, cpu_cfg.tile_y, TailStrategy::GuardWithIf, false});
            if (cpu_cfg.unroll_y > 1 && cpu_cfg.tile_y <= rem_acc_y) {
                st.bindings.push_back({ps.yi_var, LoopAnnotation::Unroll, false});
                ps.yi_is_unrolled = true;
                ps.uy_used = cpu_cfg.tile_y;
            }
        } else if (!is_root && cpu_cfg.unroll_y > 1 && dy.extent_est >= 2 && rem_acc_y >= 2) {
            const int uy = static_cast<int>(
                (std::min)(static_cast<int64_t>((std::min)(cpu_cfg.unroll_y, rem_acc_y)), dy.extent_est));
            if (uy >= 2) {
                std::tie(ps.yo_var, ps.yi_var) = split_and_unroll(st, dy.var, uy, "pg_yo", "pg_yi", used_vars);
                ps.yi_is_unrolled = true;
                ps.uy_used = uy;
            } else {
                ps.yo_var = dy.var;
            }
        } else {
            ps.yo_var = dy.var;
        }
    }

    // Third pure-axis accumulator unrolling (`uc` for 3D contractions, or small RGB/RGBA channel <= 4
    // when an RVar-bound producer is channel-independent so loads CSE across channels).
    const int rem_acc_c = (std::max)(1, max_acc_regs / (ps.ux * ps.uy_used));
    if (ax.z_dim_idx >= 0 && rem_acc_c >= 2) {
        const DimBound &dc = dims.pure_dims[ax.z_dim_idx];
        int uc = 1;
        if (expose_outer_rvar && dc.extent_est >= 2 && dc.extent_est <= 4 && dc.extent_est <= rem_acc_c) {
            uc = static_cast<int>(dc.extent_est);
        } else if (cpu_cfg.unroll_c > 1 && dc.extent_est >= 2) {
            uc = static_cast<int>(
                (std::min)(static_cast<int64_t>((std::min)(cpu_cfg.unroll_c, rem_acc_c)), dc.extent_est));
        }
        if (uc >= 2) {
            std::tie(ps.co_var, ps.ci_var) = split_and_unroll(st, dc.var, uc, "pg_co", "pg_ci", used_vars);
            ps.has_split_dim2 = true;
        }
    }
    return ps;
}

// Partitions stage RVars into inner (register-accumulated / AST-budget-unrolled) and outer
// (producer-staging) loops, also deciding whether Invariant 4 commutes `xo_var` inside RVars.
void partition_cpu_reduction_rvars(StageScheduleSpec &st,
                                   const StageDimsInfo &dims,
                                   const StageAnalysis *sa,
                                   const CPUReductionAxes &ax,
                                   const CPUReductionPureSplits &ps,
                                   bool expose_outer_rvar,
                                   int rvar_chunk,
                                   const HardwareProfile &hw,
                                   const CPUCandidateConfig &cpu_cfg,
                                   const GrammarConfig &gtune,
                                   std::set<std::string> &used_vars,
                                   bool &commute_x_inside_rvars,
                                   std::vector<std::string> &inner_rvar_loops,
                                   std::vector<std::string> &outer_rvar_loops) {
    const DimBound &dx = dims.pure_dims[ax.vec_dim_idx];
    const int mux_fold_div = (std::max)(1, sa ? sa->rvar_mux_branch_factor : 1);
    const int64_t stage_alu_ops = (std::max)(int64_t{1}, ((sa ? sa->ops.total_alu_ops() : int64_t{4}) + mux_fold_div - 1) / mux_fold_div);
    const uint64_t l1_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l1d_bytes_per_core :
                                  32768ULL;
    const uint64_t l1_budget = static_cast<uint64_t>(gtune.l1d_budget_fraction * static_cast<double>(l1_bytes));

    // Invariant 4 (Variance-Guided Loop Commutation `Var <-> RVar` & AST-Bounded Unrolling):
    // Commutes `xo_var` inside `RVar` loops whenever `RDom::where`/`mux` selectors depend on
    // `RVar`s and are invariant to `dx.var`, provided one row fits in L1D.
    commute_x_inside_rvars =
        (sa && sa->has_pure_invariant_rvar_control && !ps.use_outer_2d_tile_x &&
         static_cast<uint64_t>((std::max)(int64_t{1}, dx.extent_est)) * 8ULL <= l1_budget);

    if (expose_outer_rvar && !commute_x_inside_rvars) {
        RVarPartition p = partition_stage_rvars_for_staging(
            st, dims, /*expose_outer_rvar=*/true, rvar_chunk, ps.ux * ps.uy_used > 1, gtune, used_vars);
        inner_rvar_loops = std::move(p.inner);
        outer_rvar_loops = std::move(p.outer);
        return;
    }

    int unrolled_rvar_product = 1;
    for (size_t r = 0; r < dims.rvars.size(); ++r) {
        const DimBound &rv = dims.rvars[r];
        const int max_rv_ext = commute_x_inside_rvars ?
                                   gtune.small_rvar_unroll_product_cap :
                                   gtune.small_rvar_unroll_max_extent;
        if (rv.is_constant && rv.extent_est >= 2 && rv.extent_est <= max_rv_ext &&
            unrolled_rvar_product * rv.extent_est <= gtune.small_rvar_unroll_product_cap &&
            static_cast<int64_t>(unrolled_rvar_product) * rv.extent_est * stage_alu_ops <=
                gtune.max_unrolled_rvar_ast_ops) {
            const int rf = static_cast<int>(rv.extent_est);
            const auto [ro, ri] = split_and_unroll(st, rv.var, rf, "pg_ro", "pg_ri", used_vars, /*is_rvar=*/true);
            inner_rvar_loops.push_back(ri);
            inner_rvar_loops.push_back(ro);
            unrolled_rvar_product *= rf;
        } else if (r == 0 && rv.extent_est >= 16 && cpu_cfg.unroll_x > 1 && unrolled_rvar_product == 1) {
            const auto [ro, ri] = split_and_unroll(st, rv.var, 2, "pg_ro", "pg_ri", used_vars, /*is_rvar=*/true);
            inner_rvar_loops.push_back(ri);
            inner_rvar_loops.push_back(ro);
            unrolled_rvar_product *= 2;
        } else {
            inner_rvar_loops.push_back(rv.var);
        }
    }
}

// Emits the final inner-to-outer loop order and outer parallel bindings for a CPU associative
// reduction stage, keeping tile-local loops inside `outer_rvar_loops` so staged producers
// evaluate once per 2D tile.
void order_and_parallelize_cpu_reduction(StageScheduleSpec &st,
                                         const StageDimsInfo &dims,
                                         const CPUReductionAxes &ax,
                                         const CPUReductionPureSplits &ps,
                                         bool is_root,
                                         bool commute_x_inside_rvars,
                                         const std::vector<std::string> &inner_rvar_loops,
                                         const std::vector<std::string> &outer_rvar_loops,
                                         const CPUCandidateConfig &cpu_cfg,
                                         int eff_threads,
                                         std::set<std::string> &used_vars) {
    if (!ps.xi_var.empty()) {
        st.reorder_vars.push_back(ps.xi_var);
    }
    if (!ps.xoi_var.empty()) {
        st.reorder_vars.push_back(ps.xoi_var);
    }
    if (commute_x_inside_rvars && !ps.xo_var.empty()) {
        st.reorder_vars.push_back(ps.xo_var);
    }
    if (ps.yi_is_unrolled) {
        st.reorder_vars.push_back(ps.yi_var);
    }
    if (!ps.ci_var.empty()) {
        st.reorder_vars.push_back(ps.ci_var);
    }
    for (const std::string &rv_name : inner_rvar_loops) {
        st.reorder_vars.push_back(rv_name);
    }
    if (!ps.xti_var.empty()) {
        st.reorder_vars.push_back(ps.xti_var);
    }
    if (!ps.yi_var.empty() && !ps.yi_is_unrolled) {
        st.reorder_vars.push_back(ps.yi_var);
    }

    auto append_remaining_pures = [&](std::vector<std::string> *also_collect) {
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (static_cast<size_t>(i) == ax.vec_dim_idx || i == ax.y_dim_idx ||
                (ps.has_split_dim2 && i == ax.z_dim_idx)) {
                continue;
            }
            if (also_collect != nullptr) {
                also_collect->push_back(dims.pure_dims[i].var);
            }
            st.reorder_vars.push_back(dims.pure_dims[i].var);
        }
    };

    if (!outer_rvar_loops.empty() && !is_root) {
        if (!commute_x_inside_rvars && !ps.xo_var.empty()) {
            st.reorder_vars.push_back(ps.xo_var);
        }
        if (!ps.yo_var.empty()) {
            st.reorder_vars.push_back(ps.yo_var);
        }
        if (!ps.co_var.empty()) {
            st.reorder_vars.push_back(ps.co_var);
        }
        append_remaining_pures(nullptr);
        for (const std::string &rv_name : outer_rvar_loops) {
            st.reorder_vars.push_back(rv_name);
        }
        return;
    }

    const bool xo_outside_ro = (!outer_rvar_loops.empty() && is_root &&
                                (ps.use_outer_2d_tile_x || ps.yo_var.empty()));
    if (!outer_rvar_loops.empty() && is_root) {
        if (!xo_outside_ro && !commute_x_inside_rvars && !ps.xo_var.empty()) {
            st.reorder_vars.push_back(ps.xo_var);
        }
        if (!ps.co_var.empty()) {
            st.reorder_vars.push_back(ps.co_var);
        }
        for (const std::string &rv_name : outer_rvar_loops) {
            st.reorder_vars.push_back(rv_name);
        }
    } else {
        if (!commute_x_inside_rvars && !ps.xo_var.empty()) {
            st.reorder_vars.push_back(ps.xo_var);
        }
        if (!ps.co_var.empty()) {
            st.reorder_vars.push_back(ps.co_var);
        }
    }

    std::vector<std::string> outer_pures;
    if (xo_outside_ro && !commute_x_inside_rvars && !ps.xo_var.empty()) {
        outer_pures.push_back(ps.xo_var);
        st.reorder_vars.push_back(ps.xo_var);
    }
    if (!ps.yo_var.empty()) {
        outer_pures.push_back(ps.yo_var);
        st.reorder_vars.push_back(ps.yo_var);
    }
    append_remaining_pures(&outer_pures);

    const DimBound &dx = dims.pure_dims[ax.vec_dim_idx];
    if (is_root && eff_threads > 1) {
        if (outer_pures.size() >= 2 && cpu_cfg.fuse_outer_parallel) {
            std::string par_var = make_unique_var("pg_par", used_vars);
            st.fuses.push_back({outer_pures[outer_pures.size() - 2], outer_pures.back(), par_var});
            st.bindings.push_back({par_var, LoopAnnotation::Parallel, false});
        } else if (!outer_pures.empty()) {
            st.bindings.push_back({outer_pures.back(), LoopAnnotation::Parallel, false});
        } else if (dx.extent_est >= (std::max)(2, ps.v_lanes) * 2) {
            st.bindings.push_back({ps.xo_var, LoopAnnotation::Parallel, false});
        }
    }
}

// Schedules an associative CPU reduction stage with `.rfactor()`, `TensorTiler` channel-first
// blocking, or register-bounded `(ux, uy, uc)` FMA accumulation and optional outer `RVar` staging.
// Mutates `st` and `used_vars`, and `spec`'s tile fields when a TensorTiler micro-kernel applies.
void apply_cpu_associative_reduction_stage(StageScheduleSpec &st,
                                           FuncScheduleSpec &spec,
                                           const FuncNode &node,
                                           const StageDimsInfo &dims,
                                           const StageAnalysis *sa,
                                           const AssocCheckInfo &assoc,
                                           const CPUCandidateConfig &cpu_cfg,
                                           const Target &target,
                                           const HardwareProfile &hw,
                                           const GrammarConfig &gtune,
                                           int natural_v,
                                           int eff_threads,
                                           bool has_parallelism_deficit,
                                           std::set<std::string> &used_vars) {
    const bool is_root = (spec.placement == PlacementKind::ComputeRoot);

    if (try_schedule_cpu_rfactor_reduction(
            st, dims, assoc, cpu_cfg, is_root, natural_v, eff_threads, has_parallelism_deficit, used_vars)) {
        return;
    }
    if (dims.pure_dims.empty()) {
        return;
    }

    // `TensorTiler` 3D channel-first CPU micro-kernel on an associative reduction:
    if (cpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
        (!node.is_output || (sa && sa->reuse_lane_dim == 0)) &&
        apply_cpu_nd_channel_first_tiling(
            spec, st, node, dims, /*is_update_stage=*/true, target, hw, cpu_cfg, gtune, used_vars)) {
        return;
    }

    // Bound 2D/3D FMA register accumulator product `ux * uy * uc <= floor(register_accum_utilization_cap * R_vec)`.
    const int max_acc_regs = cpu_acc_reg_cap(hw, gtune);
    const int64_t rdom_total = compute_rdom_total_extent(dims);
    const bool expose_outer_rvar =
        ((sa && sa->has_rvar_bound_producer && rdom_total >= 8) || cpu_cfg.rvar_chunk > 0);
    const int rvar_chunk = cpu_cfg.rvar_chunk > 0 ? cpu_cfg.rvar_chunk : gtune.rvar_stage_chunk_size;

    const CPUReductionAxes ax = select_cpu_reduction_pure_axes(node, dims, sa, cpu_cfg, gtune, natural_v);
    const CPUReductionPureSplits ps = split_cpu_reduction_pure_axes(
        st, node, dims, sa, ax, is_root, expose_outer_rvar, natural_v, max_acc_regs, cpu_cfg, gtune, used_vars);

    bool commute_x_inside_rvars = false;
    std::vector<std::string> inner_rvar_loops;
    std::vector<std::string> outer_rvar_loops;
    partition_cpu_reduction_rvars(
        st, dims, sa, ax, ps, expose_outer_rvar, rvar_chunk, hw, cpu_cfg, gtune, used_vars,
        commute_x_inside_rvars, inner_rvar_loops, outer_rvar_loops);

    order_and_parallelize_cpu_reduction(
        st, dims, ax, ps, is_root, commute_x_inside_rvars, inner_rvar_loops, outer_rvar_loops,
        cpu_cfg, eff_threads, used_vars);
}

}  // namespace

void apply_cpu_update_stage(StageScheduleSpec &st,
                            FuncScheduleSpec &spec,
                            const FuncNode &node,
                            int stage_index,
                            const StageDimsInfo &dims,
                            const StageAnalysis *sa,
                            const AssocCheckInfo &assoc,
                            bool is_seq_recurrence,
                            bool is_scatter,
                            const CPUCandidateConfig &cpu_cfg,
                            const Target &target,
                            const HardwareProfile &hw,
                            const GrammarConfig &gtune,
                            int natural_v,
                            int eff_threads,
                            std::set<std::string> &used_vars) {
    const bool all_static =
        !node.root_bounds.empty() &&
        std::all_of(node.root_bounds.begin(), node.root_bounds.end(),
                    [](const DimBound &db) { return db.is_constant; }) &&
        std::all_of(node.stages.begin(), node.stages.end(), [](const StageAnalysis &s) {
            return std::all_of(s.rvars.begin(), s.rvars.end(),
                               [](const DimBound &rv) { return rv.is_constant; });
        });
    if (all_static && spec.placement == PlacementKind::ComputeRoot && eff_threads > 1) {
        const int64_t tot_ops = total_node_work_ops(node);
        if (tot_ops < gtune.min_parallel_work_ops && node.estimated_root_bytes < 65536) {
            TuningConfig model_tuning;
            model_tuning.grammar = gtune;
            const HardwareModel hw_model = HardwareModel::from_profile(target, hw, model_tuning);
            if (!hw_model.costs.parallel_payoff_positive(
                    eff_threads, tot_ops, (std::max)(int64_t{0}, node.estimated_root_bytes) * 2)) {
                eff_threads = 1;
                if (is_directive_allowed(gtune, ScheduleDirective::NeverPartitionAll)) {
                    spec.never_partition_all = true;
                }
            }
        }
    }
    if (dims.rvars.empty()) {
        apply_cpu_pure_update_stage(st, spec, node, dims, sa, gtune, natural_v, eff_threads, used_vars);
    } else if (is_seq_recurrence) {
        apply_cpu_sequential_recurrence_stage(
            st, spec, node, dims, cpu_cfg, hw, natural_v, eff_threads, used_vars);
    } else {
        const int reg_unroll_cap = max_live_ssa_unroll(
            node, stage_index, hw, /*is_gpu=*/false, gtune.register_accum_utilization_cap);
        const bool deficit = has_cpu_parallelism_deficit(dims, is_scatter, natural_v, eff_threads);
        if (is_scatter) {
            apply_cpu_scatter_update_stage(
                st, spec, node, dims, assoc, cpu_cfg, eff_threads, reg_unroll_cap, deficit, used_vars);
        } else {
            apply_cpu_associative_reduction_stage(
                st, spec, node, dims, sa, assoc, cpu_cfg, target, hw, gtune, natural_v, eff_threads, deficit, used_vars);
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
