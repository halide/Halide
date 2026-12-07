#include "RuleReduction.h"

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

namespace {

// Returns true when `st` contains any split, reorder, fuse, binding, atomic, or rfactor directive.
bool has_stage_directives(const StageScheduleSpec &st) {
    return !st.splits.empty() || !st.reorder_vars.empty() || !st.fuses.empty() ||
           !st.bindings.empty() || st.use_atomic || st.rfactor.enabled;
}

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
bool supports_gpu_atomic_type(const Target &target, Type t) {
    if (t.bits() != 32) {
        return false;
    }
    if (t.is_float()) {
        return target.has_feature(Target::CUDA);
    }
    if (t.is_int() || t.is_uint()) {
        return target.has_feature(Target::CUDA) ||
               target.has_feature(Target::Metal) ||
               target.has_feature(Target::Vulkan) ||
               target.has_feature(Target::D3D12Compute) ||
               target.has_feature(Target::OpenCL);
    }
    return false;
}

// Computes the product of estimated reduction extents across `dims.rvars` (clamped at 2^30).
// Inputs: `dims`. Outputs: `int64_t`. Side effects: none.
int64_t compute_rdom_total_extent(const StageDimsInfo &dims) {
    int64_t prod = 1;
    for (const DimBound &rv : dims.rvars) {
        prod = (std::min)(int64_t{1} << 30, prod * (std::max)(int64_t{1}, rv.extent_est));
    }
    return prod;
}

// Partitions stage `RVar`s into `inner_rvars` (inside GPUThread / CPU micro-tile) and
// `outer_rvars` (outside GPUThread / CPU micro-tile for producer tile staging), splitting
// the dominant `RVar` by `chunk` when its extent is `>= 2 * chunk`.
// Inputs: `dims`, `expose_outer_rvar`, `chunk`, `unroll_small_inner`.
// Side effects: appends any split/unroll directives to `st` and populates `inner_rvars`/`outer_rvars`.
void partition_stage_rvars_for_staging(StageScheduleSpec &st,
                                       const StageDimsInfo &dims,
                                       bool expose_outer_rvar,
                                       int chunk,
                                       bool unroll_small_inner,
                                       const GrammarTuningConfig &gtune,
                                       std::set<std::string> &used_vars,
                                       std::vector<std::string> &inner_rvars,
                                       std::vector<std::string> &outer_rvars) {
    inner_rvars.clear();
    outer_rvars.clear();
    if (!expose_outer_rvar || dims.rvars.empty()) {
        for (const DimBound &rv : dims.rvars) {
            inner_rvars.push_back(rv.var);
        }
        return;
    }

    int split_cand = -1;
    const int eff_chunk = (std::max)(2, chunk);
    for (int i = 0; i < static_cast<int>(dims.rvars.size()); ++i) {
        if (dims.rvars[i].extent_est >= 2 * static_cast<int64_t>(eff_chunk) &&
            (split_cand < 0 || dims.rvars[i].extent_est > dims.rvars[split_cand].extent_est)) {
            split_cand = i;
        }
    }

    if (split_cand >= 0) {
        for (int i = 0; i < static_cast<int>(dims.rvars.size()); ++i) {
            const DimBound &rv = dims.rvars[i];
            if (i == split_cand) {
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv.var, ro, ri, eff_chunk, TailStrategy::GuardWithIf, true});
                if (unroll_small_inner && eff_chunk <= gtune.max_register_tile_dim) {
                    st.bindings.push_back({ri, LoopAnnotation::Unroll, true});
                    inner_rvars.push_back(ri);
                } else if (unroll_small_inner && eff_chunk >= 8 && (eff_chunk % 4) == 0) {
                    // Law 3: Unroll inner 4-step outer-product sub-chunk inside `pg_ri` so register
                    // contractions pipeline shared-memory loads across 4 FMA steps per loop trip.
                    std::string rio = make_unique_var("pg_rio", used_vars);
                    std::string rii = make_unique_var("pg_rii", used_vars);
                    st.splits.push_back({ri, rio, rii, 4, TailStrategy::GuardWithIf, true});
                    st.bindings.push_back({rii, LoopAnnotation::Unroll, true});
                    inner_rvars.push_back(rii);
                    inner_rvars.push_back(rio);
                } else {
                    inner_rvars.push_back(ri);
                }
                outer_rvars.push_back(ro);
            } else if (rv.is_constant && rv.extent_est >= 2 &&
                       rv.extent_est <= gtune.small_rvar_unroll_max_extent) {
                const int rf = static_cast<int>(rv.extent_est);
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv.var, ro, ri, rf, TailStrategy::GuardWithIf, true});
                if (unroll_small_inner) {
                    st.bindings.push_back({ri, LoopAnnotation::Unroll, true});
                }
                inner_rvars.push_back(ri);
                inner_rvars.push_back(ro);
            } else {
                inner_rvars.push_back(rv.var);
            }
        }
        return;
    }

    for (const DimBound &rv : dims.rvars) {
        outer_rvars.push_back(rv.var);
    }
}

// Schedules a GPU update stage (`ComputeRoot` block/thread tiling with optional register
// coarsening, `ro` panel staging, and small-grid atomic scatter, or `GPUShared` cooperative tiling).
// Mutates `st` and `used_vars`.
void apply_gpu_update_stage(StageScheduleSpec &st,
                            const FuncScheduleSpec &spec,
                            const FuncNode &node,
                            const StageDimsInfo &dims,
                            const std::vector<int64_t> *compute_box_extents,
                            const StageAnalysis *sa,
                            const AssocCheckInfo &assoc,
                            bool is_seq_recurrence,
                            bool is_scatter,
                            const Target &target,
                            const HardwareProfile &hw,
                            const GPUCandidateConfig &gpu_cfg,
                            const GrammarTuningConfig &gtune,
                            std::set<std::string> &used_vars) {
    const int max_threads = (std::max)(32, hw.gpu.max_threads_per_threadgroup > 0 ?
                                               hw.gpu.max_threads_per_threadgroup :
                                               gtune.portable_gpu_max_workgroup);
    const int warp = (std::max)(16, hw.gpu.warp_or_simdgroup_width > 0 ?
                                        hw.gpu.warp_or_simdgroup_width :
                                        32);
    const Type out_t = widest_output_type(node);
    const bool gpu_atomic_ok = assoc.associative && assoc.commutative && !assoc.lhs_self_referential &&
                               node.num_tuple_elements == 1 &&
                               supports_gpu_atomic_type(target, out_t);
    const int64_t rdom_total = compute_rdom_total_extent(dims);
    const bool expose_outer_rvar =
        !is_seq_recurrence && !is_scatter &&
        ((sa && sa->has_rvar_bound_producer && rdom_total >= 8) ||
         gpu_cfg.stage_rvar_in_shared || gpu_cfg.rvar_chunk > 0);
    const int rvar_chunk = gpu_cfg.rvar_chunk > 0 ? gpu_cfg.rvar_chunk : gtune.rvar_stage_chunk_size;

    if (spec.placement == PlacementKind::ComputeRoot) {
        if (dims.pure_dims.empty()) {
            if (dims.rvars.empty() || is_seq_recurrence) {
                return;
            }
            const DimBound &rv0 = dims.rvars.back();
            if (gpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel && gpu_atomic_ok && rv0.extent_est >= 32) {
                st.use_atomic = true;
                const bool use_lanes = gpu_cfg.use_gpu_lanes && target_supports_gpu_lanes(target, hw);
                const int b1 = use_lanes ?
                                   warp :
                                   clamp_int(warp * 4, warp, (std::min)(max_threads, gtune.portable_gpu_max_workgroup));
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv0.var, ro, ri, b1, TailStrategy::GuardWithIf, true});
                for (size_t i = 0; i + 1 < dims.rvars.size(); ++i) {
                    st.reorder_vars.push_back(dims.rvars[i].var);
                }
                st.reorder_vars.push_back(ri);
                st.reorder_vars.push_back(ro);
                st.bindings.push_back({ri, use_lanes ? LoopAnnotation::GPULane : LoopAnnotation::GPUThread, true});
                st.bindings.push_back({ro, LoopAnnotation::GPUBlock, true});
            } else if (gpu_cfg.rdom_strategy == RDomStrategy::RFactorParallel &&
                       assoc.associative && assoc.all_binary_self_update && rv0.extent_est >= 32) {
                st.rfactor.enabled = true;
                st.rfactor.rvar_name = rv0.var;
                st.rfactor.outer_rvar_name = make_unique_var("pg_rfo", used_vars);
                st.rfactor.inner_rvar_name = make_unique_var("pg_rfi", used_vars);
                st.rfactor.helper_var_name = make_unique_var("pg_rf_u", used_vars);
                st.rfactor.factor = clamp_int(gpu_cfg.rfactor_split, 2, 32);
                st.rfactor.vectorize_intermediate = false;
            }
            return;
        }

        if (dims.pure_dims.size() == 1) {
            if (is_scatter && !dims.rvars.empty() && gpu_atomic_ok &&
                gpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel &&
                dims.rvars.back().extent_est >= warp) {
                // Law 4: Coalesce 1D row-histogram scatters (`hist_rows(bin(rx, y), y) += 1`) across
                // `GPULane`/`GPUThread` along `rx` with hardware atomics and bind `y` to `GPUBlock`.
                st.use_atomic = true;
                const DimBound &rv0 = dims.rvars.back();
                const bool use_lanes = gpu_cfg.use_gpu_lanes && target_supports_gpu_lanes(target, hw);
                const int b1 = use_lanes ?
                                   warp :
                                   clamp_int(warp * 2, warp, (std::min)(max_threads, gtune.portable_gpu_max_workgroup));
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv0.var, ro, ri, b1, TailStrategy::GuardWithIf, true});
                for (size_t i = 0; i + 1 < dims.rvars.size(); ++i) {
                    st.reorder_vars.push_back(dims.rvars[i].var);
                }
                st.reorder_vars.push_back(ri);
                st.reorder_vars.push_back(ro);
                st.reorder_vars.push_back(dims.pure_dims[0].var);
                st.bindings.push_back({ri, use_lanes ? LoopAnnotation::GPULane : LoopAnnotation::GPUThread, true});
                st.bindings.push_back({dims.pure_dims[0].var, LoopAnnotation::GPUBlock, false});
                return;
            }
            const int b1 = clamp_int(gpu_cfg.bx * gpu_cfg.by, warp, (std::min)(max_threads, gtune.portable_gpu_max_workgroup));
            std::string bx_var = make_unique_var("pg_bx", used_vars);
            std::string tx_var = make_unique_var("pg_tx", used_vars);
            st.splits.push_back({dims.pure_dims[0].var, bx_var, tx_var, b1, TailStrategy::GuardWithIf, false});
            std::vector<std::string> in_rv;
            std::vector<std::string> out_rv;
            partition_stage_rvars_for_staging(st, dims, expose_outer_rvar, rvar_chunk, false, gtune, used_vars, in_rv, out_rv);
            for (const std::string &rv : in_rv) {
                st.reorder_vars.push_back(rv);
            }
            st.reorder_vars.push_back(tx_var);
            for (const std::string &rv : out_rv) {
                st.reorder_vars.push_back(rv);
            }
            st.reorder_vars.push_back(bx_var);
            st.bindings.push_back({tx_var, LoopAnnotation::GPUThread, false});
            st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
            return;
        }

        // Small-grid scatter update (e.g. bilateral histogram splat): unroll bounded channel dim
        // and parallelize outer `RVar` across `GPUBlock`s via hardware atomics when SM grid is small.
        if (is_scatter && !dims.rvars.empty() && gpu_atomic_ok) {
            const int64_t est_blocks_xy =
                ((dims.pure_dims[0].extent_est + gpu_cfg.bx - 1) / (std::max)(1, gpu_cfg.bx)) *
                ((dims.pure_dims[1].extent_est + gpu_cfg.by - 1) / (std::max)(1, gpu_cfg.by));
            const int64_t min_sm_blocks = static_cast<int64_t>(
                std::ceil(gtune.gpu_min_blocks_per_sm * (std::max)(1, hw.gpu.compute_units)));
            if (est_blocks_xy < min_sm_blocks &&
                (gpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel || dims.pure_dims.size() >= 3)) {
                st.use_atomic = true;
                const int b1 = clamp_int(warp, 8, max_threads);
                std::string bx_var = make_unique_var("pg_bx", used_vars);
                std::string tx_var = make_unique_var("pg_tx", used_vars);
                st.splits.push_back({dims.pure_dims[0].var, bx_var, tx_var, b1, TailStrategy::GuardWithIf, false});

                std::string co_var;
                std::string ci_var;
                if (dims.pure_dims.size() >= 3 &&
                    dims.pure_dims.back().extent_est >= 2 &&
                    dims.pure_dims.back().extent_est <= gtune.small_rvar_unroll_product_cap * 2) {
                    const int c_ext = static_cast<int>(dims.pure_dims.back().extent_est);
                    co_var = make_unique_var("pg_co", used_vars);
                    ci_var = make_unique_var("pg_ci", used_vars);
                    st.splits.push_back({dims.pure_dims.back().var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
                    st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
                }

                if (!ci_var.empty()) {
                    st.reorder_vars.push_back(ci_var);
                }
                for (size_t ri = 0; ri + 1 < dims.rvars.size(); ++ri) {
                    st.reorder_vars.push_back(dims.rvars[ri].var);
                }
                if (!co_var.empty()) {
                    st.reorder_vars.push_back(co_var);
                }
                for (size_t pi = 2; pi + (ci_var.empty() ? 0 : 1) < dims.pure_dims.size(); ++pi) {
                    st.reorder_vars.push_back(dims.pure_dims[pi].var);
                }
                const std::string &par_rv = dims.rvars.back().var;
                st.reorder_vars.push_back(tx_var);
                st.reorder_vars.push_back(par_rv);
                st.reorder_vars.push_back(bx_var);
                st.reorder_vars.push_back(dims.pure_dims[1].var);

                st.bindings.push_back({tx_var, LoopAnnotation::GPUThread, false});
                st.bindings.push_back({par_rv, LoopAnnotation::GPUBlock, true});
                st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
                st.bindings.push_back({dims.pure_dims[1].var, LoopAnnotation::GPUBlock, false});
                return;
            }
        }

        // Law 2 (Operand Reuse-Matrix Axis Selection on GPU Update Stage):
        // When `sa->reuse_lane_dim >= 0` has >= `warp` elements (including dim 0 `c` in `conv_layer(c,x,y,n)`),
        // bind that axis to `GPULane`/`GPUThread` and unroll `(cx, cy)` across the spatial broadcast axes.
        if (gpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
            !is_seq_recurrence && !is_scatter && assoc.associative &&
            sa && sa->reuse_lane_dim >= 0 &&
            static_cast<size_t>(sa->reuse_lane_dim) < dims.pure_dims.size() &&
            dims.pure_dims[sa->reuse_lane_dim].extent_est >= warp &&
            dims.pure_dims.size() >= 3) {
            const int lane_idx = sa->reuse_lane_dim;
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
            const int avail_regs = hw.gpu.max_registers_per_thread > 0 ?
                                       (std::min)(64, hw.gpu.max_registers_per_thread) :
                                       32;
            const int acc_cap = clamp_int(
                static_cast<int>(std::floor(gtune.register_accum_utilization_cap * avail_regs)), 2, 32);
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

            std::vector<std::string> in_rv;
            std::vector<std::string> out_rv;
            partition_stage_rvars_for_staging(
                st, dims, expose_outer_rvar, rvar_chunk, cx * cy > 1, gtune, used_vars, in_rv, out_rv);

            if (!txi_var.empty()) {
                st.reorder_vars.push_back(txi_var);
            }
            if (!tyi_var.empty()) {
                st.reorder_vars.push_back(tyi_var);
            }
            for (const std::string &rv : in_rv) {
                st.reorder_vars.push_back(rv);
            }
            st.reorder_vars.push_back(tx_var);
            for (const std::string &rv : out_rv) {
                st.reorder_vars.push_back(rv);
            }
            st.reorder_vars.push_back(bx_var);
            st.reorder_vars.push_back(by_var);

            std::vector<std::string> extra = {co_var};
            st.reorder_vars.push_back(co_var);
            for (int d = 0; d < static_cast<int>(dims.pure_dims.size()); ++d) {
                if (d == lane_idx || d == sp0 || d == sp1) {
                    continue;
                }
                extra.push_back(dims.pure_dims[d].var);
                st.reorder_vars.push_back(dims.pure_dims[d].var);
            }

            const LoopAnnotation lane_ann =
                (gpu_cfg.use_gpu_lanes && target_supports_gpu_lanes(target, hw)) ?
                    LoopAnnotation::GPULane :
                    LoopAnnotation::GPUThread;
            st.bindings.push_back({tx_var, lane_ann, false});
            st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
            st.bindings.push_back({by_var, LoopAnnotation::GPUBlock, false});
            if (extra.size() == 1) {
                st.bindings.push_back({extra[0], LoopAnnotation::GPUBlock, false});
            } else {
                std::string cur = extra[0];
                for (size_t i = 1; i < extra.size(); ++i) {
                    std::string fz = make_unique_var("pg_bz", used_vars);
                    st.fuses.push_back({cur, extra[i], fz});
                    cur = fz;
                }
                st.bindings.push_back({cur, LoopAnnotation::GPUBlock, false});
            }
            return;
        }

        const int s0 = (dims.pure_dims.size() >= 3 && dims.pure_dims[0].extent_est <= 4) ? 1 : 0;
        std::string ci_var;
        std::string co_var;
        if (s0 == 1) {
            const int c_ext = static_cast<int>((std::max)(int64_t{2}, dims.pure_dims[0].extent_est));
            co_var = make_unique_var("pg_co", used_vars);
            ci_var = make_unique_var("pg_ci", used_vars);
            st.splits.push_back({dims.pure_dims[0].var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
        } else if (!is_scatter && dims.pure_dims.size() >= 3 &&
                   dims.pure_dims.back().extent_est >= 2 && dims.pure_dims.back().extent_est <= 4) {
            const int c_ext = static_cast<int>(dims.pure_dims.back().extent_est);
            co_var = make_unique_var("pg_co", used_vars);
            ci_var = make_unique_var("pg_ci", used_vars);
            st.splits.push_back({dims.pure_dims.back().var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
        }

        int bx = clamp_int(gpu_cfg.bx, 2, max_threads);
        int by = clamp_int(gpu_cfg.by, 2, (std::max)(2, max_threads / bx));
        while (bx * by > max_threads && by > 2) {
            by /= 2;
        }

        const int avail_gpu_regs = hw.gpu.max_registers_per_thread > 0 ?
                                       (std::min)(64, hw.gpu.max_registers_per_thread) :
                                       32;
        const int gpu_acc_cap = clamp_int(
            static_cast<int>(std::floor(gtune.register_accum_utilization_cap * avail_gpu_regs)), 1, 16);
        const bool allow_coarsen = !is_seq_recurrence && !is_scatter && assoc.associative;
        const int cx = (allow_coarsen && gpu_cfg.coarsen_x > 1 &&
                        dims.pure_dims[s0].extent_est >= bx * gpu_cfg.coarsen_x * 2) ?
                           (std::min)(gpu_cfg.coarsen_x, (std::min)(gtune.max_register_tile_dim, gpu_acc_cap)) :
                           1;
        const int cy = (allow_coarsen && gpu_cfg.coarsen_y > 1 &&
                        dims.pure_dims[s0 + 1].extent_est >= by * gpu_cfg.coarsen_y * 2) ?
                           (std::min)(gpu_cfg.coarsen_y, (std::min)(gtune.max_register_tile_dim, (std::max)(1, gpu_acc_cap / cx))) :
                           1;

        std::string bx_var = make_unique_var("pg_bx", used_vars);
        std::string tx_var = make_unique_var("pg_tx", used_vars);
        std::string by_var = make_unique_var("pg_by", used_vars);
        std::string ty_var = make_unique_var("pg_ty", used_vars);
        std::string txi_var;
        std::string tyi_var;

        if (cx > 1) {
            std::string txf = make_unique_var("pg_txf", used_vars);
            txi_var = make_unique_var("pg_txi", used_vars);
            st.splits.push_back({dims.pure_dims[s0].var, bx_var, txf, bx * cx, TailStrategy::GuardWithIf, false});
            st.splits.push_back({txf, tx_var, txi_var, cx, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({txi_var, LoopAnnotation::Unroll, false});
        } else {
            st.splits.push_back({dims.pure_dims[s0].var, bx_var, tx_var, bx, TailStrategy::GuardWithIf, false});
        }

        if (cy > 1) {
            std::string tyf = make_unique_var("pg_tyf", used_vars);
            tyi_var = make_unique_var("pg_tyi", used_vars);
            st.splits.push_back({dims.pure_dims[s0 + 1].var, by_var, tyf, by * cy, TailStrategy::GuardWithIf, false});
            st.splits.push_back({tyf, ty_var, tyi_var, cy, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({tyi_var, LoopAnnotation::Unroll, false});
        } else {
            st.splits.push_back({dims.pure_dims[s0 + 1].var, by_var, ty_var, by, TailStrategy::GuardWithIf, false});
        }

        std::vector<std::string> in_rv;
        std::vector<std::string> out_rv;
        partition_stage_rvars_for_staging(
            st, dims, expose_outer_rvar, rvar_chunk, cx * cy > 1, gtune, used_vars, in_rv, out_rv);

        if (!ci_var.empty()) {
            st.reorder_vars.push_back(ci_var);
        }
        if (!txi_var.empty()) {
            st.reorder_vars.push_back(txi_var);
        }
        if (!tyi_var.empty()) {
            st.reorder_vars.push_back(tyi_var);
        }
        for (const std::string &rv : in_rv) {
            st.reorder_vars.push_back(rv);
        }
        if (!co_var.empty() && s0 == 1) {
            st.reorder_vars.push_back(co_var);
        }
        st.reorder_vars.push_back(tx_var);
        st.reorder_vars.push_back(ty_var);
        for (const std::string &rv : out_rv) {
            st.reorder_vars.push_back(rv);
        }
        st.reorder_vars.push_back(bx_var);
        st.reorder_vars.push_back(by_var);

        const bool unrolled_back_c = (!ci_var.empty() && s0 == 0);
        std::vector<std::string> extra;
        if (unrolled_back_c && !co_var.empty()) {
            extra.push_back(co_var);
            st.reorder_vars.push_back(co_var);
        }
        const size_t pure_end = dims.pure_dims.size() - (unrolled_back_c ? 1 : 0);
        for (size_t i = static_cast<size_t>(s0 + 2); i < pure_end; ++i) {
            extra.push_back(dims.pure_dims[i].var);
            st.reorder_vars.push_back(dims.pure_dims[i].var);
        }

        const LoopAnnotation tx_ann =
            (gpu_cfg.use_gpu_lanes && bx == warp && target_supports_gpu_lanes(target, hw)) ?
                LoopAnnotation::GPULane :
                LoopAnnotation::GPUThread;
        st.bindings.push_back({tx_var, tx_ann, false});
        st.bindings.push_back({ty_var, LoopAnnotation::GPUThread, false});
        st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
        st.bindings.push_back({by_var, LoopAnnotation::GPUBlock, false});
        if (extra.size() == 1) {
            st.bindings.push_back({extra[0], LoopAnnotation::GPUBlock, false});
        } else if (extra.size() >= 2) {
            std::string cur = extra[0];
            for (size_t i = 1; i < extra.size(); ++i) {
                std::string fz = make_unique_var("pg_bz", used_vars);
                st.fuses.push_back({cur, extra[i], fz});
                cur = fz;
            }
            st.bindings.push_back({cur, LoopAnnotation::GPUBlock, false});
        }
        return;
    }

    if (dims.pure_dims.empty() || is_seq_recurrence) {
        return;
    }

    // Law 2 (`MemoryType::Register` Block-Level Contraction Promotion):
    // When a reduction `Func` is placed at `GPUBlock` (`MemoryType::Register` with block-sized
    // `compute_box_extents`), map `(px, py)` (or `preferred_reuse_lane_dim` under `prefer_reuse_axis`)
    // to `GPUThread`/`GPULane` with contiguous `(cx, cy)` unrolled register subtiles innermost and
    // chunked `out_rv` (`pg_ro`) *outside* `GPUThread`, so cooperative `GPUShared` / `GPUSharedAsync`
    // `.in()` panels load once per `pg_ro` step while accumulators remain private in each thread's registers.
    if (spec.memory_type == MemoryType::Register &&
        gpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis &&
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
            px_var = make_unique_var("pg_ux", used_vars);
            pxi_var = make_unique_var("pg_uxi", used_vars);
            st.splits.push_back({dims.pure_dims[sp0].var, px_var, pxi_var, cx, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({pxi_var, LoopAnnotation::Unroll, false});
        }
        if (cy > 1) {
            py_var = make_unique_var("pg_uy", used_vars);
            pyi_var = make_unique_var("pg_uyi", used_vars);
            st.splits.push_back({dims.pure_dims[sp1].var, py_var, pyi_var, cy, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({pyi_var, LoopAnnotation::Unroll, false});
        }

        std::string co_var = make_unique_var("pg_uco", used_vars);
        std::string tx_var = make_unique_var("pg_utx", used_vars);
        st.splits.push_back({dims.pure_dims[lane_idx].var, co_var, tx_var, warp, TailStrategy::GuardWithIf, false});

        std::vector<std::string> in_rv;
        std::vector<std::string> out_rv;
        partition_stage_rvars_for_staging(
            st, dims, expose_outer_rvar, rvar_chunk, cx * cy > 1, gtune, used_vars, in_rv, out_rv);

        if (!pxi_var.empty()) {
            st.reorder_vars.push_back(pxi_var);
        }
        if (!pyi_var.empty()) {
            st.reorder_vars.push_back(pyi_var);
        }
        for (const std::string &rv : in_rv) {
            st.reorder_vars.push_back(rv);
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
        for (const std::string &rv : out_rv) {
            st.reorder_vars.push_back(rv);
        }

        const LoopAnnotation lane_ann =
            (gpu_cfg.use_gpu_lanes && target_supports_gpu_lanes(target, hw)) ?
                LoopAnnotation::GPULane :
                LoopAnnotation::GPUThread;
        st.bindings.push_back({tx_var, lane_ann, false});
        return;
    }

    const int64_t blk_box_x = (compute_box_extents && !compute_box_extents->empty()) ?
                                  (*compute_box_extents)[0] :
                                  dims.pure_dims[0].extent_est;
    const int64_t blk_box_y = (compute_box_extents && compute_box_extents->size() >= 2) ?
                                  (*compute_box_extents)[1] :
                                  (dims.pure_dims.size() >= 2 ? dims.pure_dims[1].extent_est : int64_t{1});
    const bool is_block_register =
        (spec.memory_type == MemoryType::Register &&
         gpu_cfg.bx >= 2 && gpu_cfg.by >= 2 &&
         dims.pure_dims.size() >= 2 &&
         blk_box_x >= gpu_cfg.bx &&
         blk_box_y >= gpu_cfg.by);
    if (is_block_register) {
        const int bx = (std::max)(2, gpu_cfg.bx);
        const int by = (std::max)(2, gpu_cfg.by);
        const int cx = static_cast<int>((std::max)(int64_t{1}, blk_box_x / bx));
        const int cy = static_cast<int>((std::max)(int64_t{1}, blk_box_y / by));

        std::string px_var = dims.pure_dims[0].var;
        std::string py_var = dims.pure_dims[1].var;
        std::string pxi_var;
        std::string pyi_var;
        if (cx > 1) {
            px_var = make_unique_var("pg_ux", used_vars);
            pxi_var = make_unique_var("pg_uxi", used_vars);
            st.splits.push_back({dims.pure_dims[0].var, px_var, pxi_var, cx, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({pxi_var, LoopAnnotation::Unroll, false});
        }
        if (cy > 1) {
            py_var = make_unique_var("pg_uy", used_vars);
            pyi_var = make_unique_var("pg_uyi", used_vars);
            st.splits.push_back({dims.pure_dims[1].var, py_var, pyi_var, cy, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({pyi_var, LoopAnnotation::Unroll, false});
        }

        std::vector<std::string> in_rv;
        std::vector<std::string> out_rv;
        partition_stage_rvars_for_staging(
            st, dims, expose_outer_rvar, rvar_chunk, cx * cy > 1, gtune, used_vars, in_rv, out_rv);

        if (!pxi_var.empty()) {
            st.reorder_vars.push_back(pxi_var);
        }
        if (!pyi_var.empty()) {
            st.reorder_vars.push_back(pyi_var);
        }
        for (size_t d = 2; d < dims.pure_dims.size(); ++d) {
            const int64_t ext = dims.pure_dims[d].extent_est;
            if (ext >= 2 && ext <= 8) {
                std::string uo = make_unique_var("pg_uo", used_vars);
                std::string ui = make_unique_var("pg_ui", used_vars);
                st.splits.push_back({dims.pure_dims[d].var, uo, ui, static_cast<int>(ext), TailStrategy::GuardWithIf, false});
                st.bindings.push_back({ui, LoopAnnotation::Unroll, false});
                st.reorder_vars.push_back(ui);
                st.reorder_vars.push_back(uo);
            } else {
                st.reorder_vars.push_back(dims.pure_dims[d].var);
            }
        }
        for (const std::string &rv : in_rv) {
            st.reorder_vars.push_back(rv);
        }
        st.reorder_vars.push_back(px_var);
        st.reorder_vars.push_back(py_var);
        for (const std::string &rv : out_rv) {
            st.reorder_vars.push_back(rv);
        }

        const LoopAnnotation px_ann =
            (gpu_cfg.use_gpu_lanes && bx == warp && target_supports_gpu_lanes(target, hw)) ?
                LoopAnnotation::GPULane :
                LoopAnnotation::GPUThread;
        st.bindings.push_back({px_var, px_ann, false});
        st.bindings.push_back({py_var, LoopAnnotation::GPUThread, false});
        return;
    }

    // Invariant 3 (Thread-Local Register Residency): when nested inside `GPUThread`, unroll
    // bounded per-thread pure dimensions and small constant RVars so all updates hit constant registers.
    if (spec.memory_type != MemoryType::GPUShared) {
        if (is_scatter) {
            return;
        }
        int prod = 1;
        const int cap = (std::max)(4, gtune.small_rvar_unroll_product_cap);
        std::vector<std::string> inner_pures;
        std::vector<std::string> outer_pures;
        for (const DimBound &pd : dims.pure_dims) {
            if (pd.extent_est >= 2 && pd.extent_est <= cap && prod * pd.extent_est <= cap) {
                const int f = static_cast<int>(pd.extent_est);
                std::string uo = make_unique_var("pg_uo", used_vars);
                std::string ui = make_unique_var("pg_ui", used_vars);
                st.splits.push_back({pd.var, uo, ui, f, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({ui, LoopAnnotation::Unroll, false});
                inner_pures.push_back(ui);
                outer_pures.push_back(uo);
                prod *= f;
            } else {
                outer_pures.push_back(pd.var);
            }
        }
        std::vector<std::string> rv_loops;
        const int mux_fold_div = (std::max)(1, sa ? sa->rvar_mux_branch_factor : 1);
        const int64_t st_alu = (std::max)(int64_t{1},
                                          ((sa ? sa->ops.total_alu_ops() : int64_t{4}) + mux_fold_div - 1) / mux_fold_div);
        int rv_prod = 1;
        for (const DimBound &rv : dims.rvars) {
            if (rv.is_constant && rv.extent_est >= 2 &&
                rv.extent_est <= gtune.small_rvar_unroll_max_extent &&
                rv_prod * rv.extent_est <= gtune.small_rvar_unroll_product_cap &&
                static_cast<int64_t>(rv_prod) * rv.extent_est * st_alu <= gtune.max_unrolled_rvar_ast_ops) {
                const int rf = static_cast<int>(rv.extent_est);
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv.var, ro, ri, rf, TailStrategy::GuardWithIf, true});
                st.bindings.push_back({ri, LoopAnnotation::Unroll, true});
                rv_loops.push_back(ri);
                rv_loops.push_back(ro);
                rv_prod *= rf;
            } else {
                rv_loops.push_back(rv.var);
            }
        }
        if (!inner_pures.empty() || rv_prod > 1) {
            for (const std::string &ip : inner_pures) {
                st.reorder_vars.push_back(ip);
            }
            for (const std::string &rv_n : rv_loops) {
                st.reorder_vars.push_back(rv_n);
            }
            for (const std::string &op : outer_pures) {
                st.reorder_vars.push_back(op);
            }
        }
        return;
    }

    int bx = clamp_int(gpu_cfg.bx, 2, max_threads);
    int by = clamp_int(gpu_cfg.by, 2, (std::max)(2, max_threads / bx));
    while (bx * by > max_threads && by > 2) {
        by /= 2;
    }

    std::vector<std::string> in_rv;
    std::vector<std::string> out_rv;
    partition_stage_rvars_for_staging(
        st, dims, expose_outer_rvar, rvar_chunk, false, gtune, used_vars, in_rv, out_rv);

    if (dims.pure_dims.size() == 1) {
        const int b1 = clamp_int(bx * by, warp, (std::min)(max_threads, gtune.portable_gpu_max_workgroup));
        std::string pxo = make_unique_var("pg_uxo", used_vars);
        std::string pxi = make_unique_var("pg_uxi", used_vars);
        st.splits.push_back({dims.pure_dims[0].var, pxo, pxi, b1, TailStrategy::GuardWithIf, false});
        for (const std::string &rv : in_rv) {
            st.reorder_vars.push_back(rv);
        }
        st.reorder_vars.push_back(pxo);
        st.reorder_vars.push_back(pxi);
        for (const std::string &rv : out_rv) {
            st.reorder_vars.push_back(rv);
        }
        st.bindings.push_back({pxi, LoopAnnotation::GPUThread, false});
        return;
    }

    const int s0 = (dims.pure_dims.size() >= 3 && dims.pure_dims[0].extent_est <= 4) ? 1 : 0;
    std::string co_var;
    std::string ci_var;
    const bool unroll_back_c = (!is_scatter && s0 == 0 && dims.pure_dims.size() >= 3 &&
                                dims.pure_dims.back().extent_est >= 2 &&
                                dims.pure_dims.back().extent_est <= 4);
    if (unroll_back_c) {
        const int c_ext = static_cast<int>(dims.pure_dims.back().extent_est);
        co_var = make_unique_var("pg_co", used_vars);
        ci_var = make_unique_var("pg_ci", used_vars);
        st.splits.push_back({dims.pure_dims.back().var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
        st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
    }

    std::string pxo = make_unique_var("pg_uxo", used_vars);
    std::string pxi = make_unique_var("pg_uxi", used_vars);
    std::string pyo = make_unique_var("pg_uyo", used_vars);
    std::string pyi = make_unique_var("pg_uyi", used_vars);
    st.splits.push_back({dims.pure_dims[s0].var, pxo, pxi, bx, TailStrategy::GuardWithIf, false});
    st.splits.push_back({dims.pure_dims[s0 + 1].var, pyo, pyi, by, TailStrategy::GuardWithIf, false});
    if (s0 == 1) {
        st.reorder_vars.push_back(dims.pure_dims[0].var);
    } else if (!ci_var.empty()) {
        st.reorder_vars.push_back(ci_var);
    }
    for (const std::string &rv : in_rv) {
        st.reorder_vars.push_back(rv);
    }
    st.reorder_vars.push_back(pxo);
    st.reorder_vars.push_back(pyo);
    if (!co_var.empty()) {
        st.reorder_vars.push_back(co_var);
    }
    const size_t pure_end = dims.pure_dims.size() - (unroll_back_c ? 1 : 0);
    for (size_t i = static_cast<size_t>(s0 + 2); i < pure_end; ++i) {
        st.reorder_vars.push_back(dims.pure_dims[i].var);
    }
    st.reorder_vars.push_back(pxi);
    st.reorder_vars.push_back(pyi);
    for (const std::string &rv : out_rv) {
        st.reorder_vars.push_back(rv);
    }
    st.bindings.push_back({pxi, LoopAnnotation::GPUThread, false});
    st.bindings.push_back({pyi, LoopAnnotation::GPUThread, false});
}

// Schedules a CPU update stage that has no `RVar`s (e.g., boundary initialization or fixed-index
// algebraic updates) with stride-1 SIMD vectorization and outer parallelization.
// Mutates `st` and `used_vars`.
void apply_cpu_pure_update_stage(StageScheduleSpec &st,
                                 const FuncScheduleSpec &spec,
                                 const FuncNode &node,
                                 const StageDimsInfo &dims,
                                 const StageAnalysis *sa,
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
        xo_var = make_unique_var("pg_xo", used_vars);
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
    if (is_root && eff_threads > 1 && node.estimated_root_points >= 4096) {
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
// vectorizing the orthogonal pure axis inside the serial `RVar` loop. Mutates `st` and `used_vars`.
void apply_cpu_sequential_recurrence_stage(StageScheduleSpec &st,
                                           const FuncScheduleSpec &spec,
                                           const FuncNode &node,
                                           const StageDimsInfo &dims,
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
        xo_var = make_unique_var("pg_xo", used_vars);
        xi_var = make_unique_var("pg_xi", used_vars);
        // Align parallel `dx` strips to `2 * cache_line_elems` (128 B) so adjacent worker threads
        // advancing down the recurrence axis never false-share L1/L2 cache lines.
        const int safe_cl_strip = (std::max)(v_lanes, cache_line_elems * 2);
        if (is_root && safe_cl_strip > v_lanes && dx.extent_est >= safe_cl_strip * 2) {
            strip_elems = safe_cl_strip;
            std::string xblk = make_unique_var("pg_xblk", used_vars);
            xti_var = make_unique_var("pg_xti", used_vars);
            st.splits.push_back({dx.var, xo_var, xblk, strip_elems, TailStrategy::GuardWithIf, false});
            st.splits.push_back({xblk, xti_var, xi_var, v_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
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
    for (const DimBound &rv : dims.rvars) {
        st.reorder_vars.push_back(rv.var);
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
        st.rfactor.enabled = true;
        st.rfactor.rvar_name = outer_rv.var;
        st.rfactor.outer_rvar_name = make_unique_var("pg_rfo", used_vars);
        st.rfactor.inner_rvar_name = make_unique_var("pg_rfi", used_vars);
        st.rfactor.helper_var_name = make_unique_var("pg_rf_u", used_vars);
        st.rfactor.factor = chunk;
        st.rfactor.vectorize_intermediate = false;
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
            co_var = make_unique_var("pg_co", used_vars);
            std::string ci_var = make_unique_var("pg_ci", used_vars);
            st.splits.push_back({dims.pure_dims[inner_p].var, co_var, ci_var, p_ext, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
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
// Mutates `st` and `used_vars`.
void apply_cpu_associative_reduction_stage(StageScheduleSpec &st,
                                           const FuncScheduleSpec &spec,
                                           const FuncNode &node,
                                           const StageDimsInfo &dims,
                                           const StageAnalysis *sa,
                                           const AssocCheckInfo &assoc,
                                           const CPUCandidateConfig &cpu_cfg,
                                           const HardwareProfile &hw,
                                           const GrammarTuningConfig &gtune,
                                           int natural_v,
                                           int eff_threads,
                                           bool has_parallelism_deficit,
                                           std::set<std::string> &used_vars) {
    const bool is_root = (spec.placement == PlacementKind::ComputeRoot);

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
                             target_rv.extent_est >= 8 &&
                             has_parallelism_deficit;

    if (cpu_cfg.rdom_strategy == RDomStrategy::RFactorParallel && is_root && can_rfactor) {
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
            const int slices = clamp_int(cpu_cfg.rfactor_split > 1 ? cpu_cfg.rfactor_split : eff_threads,
                                         2, 32);
            chunk = clamp_int(
                static_cast<int>((target_rv.extent_est + slices - 1) / slices),
                2, static_cast<int>(target_rv.extent_est));
        }

        st.rfactor.enabled = true;
        st.rfactor.rvar_name = target_rv.var;
        st.rfactor.outer_rvar_name = make_unique_var("pg_rfo", used_vars);
        st.rfactor.inner_rvar_name = make_unique_var("pg_rfi", used_vars);
        st.rfactor.helper_var_name = make_unique_var("pg_rf_u", used_vars);
        st.rfactor.factor = chunk;
        st.rfactor.vectorize_intermediate = vec_intm;

        if (!dims.pure_dims.empty()) {
            const DimBound &dx = dims.pure_dims[0];
            const int v_lanes = effective_vector_lanes(natural_v, dx.extent_est);
            if (v_lanes >= 2) {
                std::string xo = make_unique_var("pg_xo", used_vars);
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
        return;
    }

    if (dims.pure_dims.empty()) {
        return;
    }

    // Bound 2D/3D FMA register accumulator product `ux * uy * uc <= floor(register_accum_utilization_cap * R_vec)`.
    const int num_vec_regs = (std::max)(8, hw.simd.num_vector_registers);
    const int max_acc_regs = clamp_int(
        static_cast<int>(std::floor(gtune.register_accum_utilization_cap * num_vec_regs)), 2, 24);
    const int64_t rdom_total = compute_rdom_total_extent(dims);
    const bool expose_outer_rvar =
        ((sa && sa->has_rvar_bound_producer && rdom_total >= 8) || cpu_cfg.rvar_chunk > 0);
    const int rvar_chunk = cpu_cfg.rvar_chunk > 0 ? cpu_cfg.rvar_chunk : gtune.rvar_stage_chunk_size;

    // Extension 1 (Operand Reuse-Matrix Axis Selection on CPU):
    // Select `sa->reuse_lane_dim` as the SIMD vector axis when `prefer_reuse_axis` is active
    // and storage order matches (`!node.is_output || reuse_lane_dim == 0`), pairing it with
    // `sa->broadcast_partner_dims` for outer-product `(uy, uc)` register blocking.
    size_t vec_dim_idx = 0;
    if (cpu_cfg.prefer_reuse_axis && gtune.enable_reuse_matrix_axis && sa &&
        sa->reuse_lane_dim >= 0 &&
        static_cast<size_t>(sa->reuse_lane_dim) < dims.pure_dims.size() &&
        dims.pure_dims[sa->reuse_lane_dim].extent_est >= natural_v &&
        (!node.is_output || sa->reuse_lane_dim == 0)) {
        vec_dim_idx = static_cast<size_t>(sa->reuse_lane_dim);
    }

    int y_dim_idx = -1;
    int z_dim_idx = -1;
    if (vec_dim_idx != 0 && sa && !sa->broadcast_partner_dims.empty()) {
        for (int pd : sa->broadcast_partner_dims) {
            if (pd >= 0 && static_cast<size_t>(pd) < dims.pure_dims.size() &&
                static_cast<size_t>(pd) != vec_dim_idx) {
                if (y_dim_idx < 0) {
                    y_dim_idx = pd;
                } else if (z_dim_idx < 0) {
                    z_dim_idx = pd;
                    break;
                }
            }
        }
    }
    for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
        if (static_cast<size_t>(i) == vec_dim_idx || i == y_dim_idx || i == z_dim_idx) {
            continue;
        }
        if (y_dim_idx < 0) {
            y_dim_idx = i;
        } else if (z_dim_idx < 0) {
            z_dim_idx = i;
            break;
        }
    }

    const DimBound &dx = dims.pure_dims[vec_dim_idx];
    const int req_v_mult = clamp_int(cpu_cfg.vec_width_mult, 1, gtune.max_vector_multiple);
    const int base_v = (dx.extent_est >= static_cast<int64_t>(natural_v) * req_v_mult) ?
                           (natural_v * req_v_mult) :
                           natural_v;
    const int v_lanes = effective_vector_lanes(base_v, dx.extent_est);
    const int ux = (cpu_cfg.unroll_x > 1 && v_lanes >= 2 &&
                    dx.extent_est >= static_cast<int64_t>(v_lanes) * cpu_cfg.unroll_x) ?
                       (std::min)(cpu_cfg.unroll_x, max_acc_regs) :
                       1;

    std::string xo_var = dx.var;
    std::string xti_var;
    std::string xi_var;
    std::string xoi_var;
    const bool use_outer_2d_tile_x =
        (is_root && expose_outer_rvar && cpu_cfg.tile_x > v_lanes * ux &&
         dx.extent_est >= static_cast<int64_t>(cpu_cfg.tile_x) * 2);

    if (v_lanes >= 2) {
        xo_var = make_unique_var("pg_xo", used_vars);
        xi_var = make_unique_var("pg_xi", used_vars);
        if (use_outer_2d_tile_x) {
            const int tx_l2 = ((cpu_cfg.tile_x + v_lanes - 1) / v_lanes) * v_lanes;
            std::string xtile = make_unique_var("pg_xtile", used_vars);
            xti_var = make_unique_var("pg_xti", used_vars);
            st.splits.push_back({dx.var, xo_var, xtile, tx_l2, TailStrategy::GuardWithIf, false});
            st.splits.push_back({xtile, xti_var, xi_var, v_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
        } else if (ux > 1) {
            std::string xvec = make_unique_var("pg_xvec", used_vars);
            xoi_var = make_unique_var("pg_xoi", used_vars);
            st.splits.push_back({dx.var, xo_var, xvec, v_lanes * ux, TailStrategy::GuardWithIf, false});
            st.splits.push_back({xvec, xoi_var, xi_var, v_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
            st.bindings.push_back({xoi_var, LoopAnnotation::Unroll, false});
        } else {
            st.splits.push_back({dx.var, xo_var, xi_var, v_lanes, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
        }
    }

    const int rem_acc_y = (std::max)(1, max_acc_regs / ux);
    std::string yo_var;
    std::string yi_var;
    bool yi_is_unrolled = false;
    int uy_used = 1;
    if (y_dim_idx >= 0) {
        const DimBound &dy = dims.pure_dims[y_dim_idx];
        if (is_root && cpu_cfg.tile_y >= 2 && dy.extent_est > cpu_cfg.tile_y) {
            yo_var = make_unique_var("pg_yo", used_vars);
            yi_var = make_unique_var("pg_yi", used_vars);
            st.splits.push_back({dy.var, yo_var, yi_var, cpu_cfg.tile_y, TailStrategy::GuardWithIf, false});
            if (cpu_cfg.unroll_y > 1 && cpu_cfg.tile_y <= rem_acc_y) {
                st.bindings.push_back({yi_var, LoopAnnotation::Unroll, false});
                yi_is_unrolled = true;
                uy_used = cpu_cfg.tile_y;
            }
        } else if (!is_root && cpu_cfg.unroll_y > 1 && dy.extent_est >= 2 && rem_acc_y >= 2) {
            const int uy = static_cast<int>((std::min)(static_cast<int64_t>((std::min)(cpu_cfg.unroll_y, rem_acc_y)), dy.extent_est));
            if (uy >= 2) {
                yo_var = make_unique_var("pg_yo", used_vars);
                yi_var = make_unique_var("pg_yi", used_vars);
                st.splits.push_back({dy.var, yo_var, yi_var, uy, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({yi_var, LoopAnnotation::Unroll, false});
                yi_is_unrolled = true;
                uy_used = uy;
            } else {
                yo_var = dy.var;
            }
        } else {
            yo_var = dy.var;
        }
    }

    // Third pure-axis accumulator unrolling (`uc` for 3D contractions, or small RGB/RGBA channel `<= 4`
    // when an RVar-bound producer is channel-independent so loads CSE across channels).
    const int rem_acc_c = (std::max)(1, max_acc_regs / (ux * uy_used));
    std::string co_var;
    std::string ci_var;
    bool has_split_dim2 = false;
    if (z_dim_idx >= 0 && rem_acc_c >= 2) {
        const DimBound &dc = dims.pure_dims[z_dim_idx];
        int uc = 1;
        if (expose_outer_rvar && dc.extent_est >= 2 && dc.extent_est <= 4 && dc.extent_est <= rem_acc_c) {
            uc = static_cast<int>(dc.extent_est);
        } else if (cpu_cfg.unroll_c > 1 && dc.extent_est >= 2) {
            uc = static_cast<int>((std::min)(static_cast<int64_t>((std::min)(cpu_cfg.unroll_c, rem_acc_c)), dc.extent_est));
        }
        if (uc >= 2) {
            co_var = make_unique_var("pg_co", used_vars);
            ci_var = make_unique_var("pg_ci", used_vars);
            st.splits.push_back({dc.var, co_var, ci_var, uc, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
            has_split_dim2 = true;
        }
    }

    std::vector<std::string> inner_rvar_loops;
    std::vector<std::string> outer_rvar_loops;
    const int mux_fold_div = (std::max)(1, sa ? sa->rvar_mux_branch_factor : 1);
    const int64_t stage_alu_ops = (std::max)(int64_t{1},
                                             ((sa ? sa->ops.total_alu_ops() : int64_t{4}) + mux_fold_div - 1) / mux_fold_div);
    const uint64_t l1_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                  hw.cache_hierarchy.l1d_bytes_per_core :
                                  32768ULL;
    const uint64_t l1_budget = static_cast<uint64_t>(gtune.l1d_budget_fraction * static_cast<double>(l1_bytes));
    // Invariant 4 (Variance-Guided Loop Commutation `Var <-> RVar` & AST-Bounded Unrolling):
    // Approach: Commutes the stride-1 SIMD pure loop (`xo_var`) *inside* `RVar` loops whenever
    //   `RDom::where` predicates or `Select` (`mux`) selectors depend on `RVar`s and are invariant
    //   to `dx.var`, provided one row along `dx` fits within L1D (`l1_budget`).
    // Key Points:
    //   - Hoists predicate evaluation and buffer-pointer selection out of the inner SIMD loop while
    //     preserving exact per-pixel sequential `RVar` order (`!has_sequential_self_dep && !has_scatter`).
    //   - Unrolls constant-extent `RVar`s up to the instruction-cache AST budget
    //     `rvar_trips * stage_alu_ops <= gtune.max_unrolled_rvar_ast_ops`, allowing Halide's
    //     simplifier to constant-fold `mux`/`select` dispatch tables into direct vector operations.
    const bool commute_x_inside_rvars =
        (sa && sa->has_pure_invariant_rvar_control && !use_outer_2d_tile_x &&
         static_cast<uint64_t>((std::max)(int64_t{1}, dx.extent_est)) * 8ULL <= l1_budget);

    if (expose_outer_rvar && !commute_x_inside_rvars) {
        partition_stage_rvars_for_staging(
            st, dims, /*expose_outer_rvar=*/true, rvar_chunk, ux * uy_used > 1,
            gtune, used_vars, inner_rvar_loops, outer_rvar_loops);
    } else {
        int unrolled_rvar_product = 1;
        for (size_t r = 0; r < dims.rvars.size(); ++r) {
            const DimBound &rv = dims.rvars[r];
            const int max_rv_ext = commute_x_inside_rvars ?
                                       gtune.small_rvar_unroll_product_cap :
                                       gtune.small_rvar_unroll_max_extent;
            if (rv.is_constant && rv.extent_est >= 2 &&
                rv.extent_est <= max_rv_ext &&
                unrolled_rvar_product * rv.extent_est <= gtune.small_rvar_unroll_product_cap &&
                static_cast<int64_t>(unrolled_rvar_product) * rv.extent_est * stage_alu_ops <=
                    gtune.max_unrolled_rvar_ast_ops) {
                const int rf = static_cast<int>(rv.extent_est);
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv.var, ro, ri, rf, TailStrategy::GuardWithIf, true});
                st.bindings.push_back({ri, LoopAnnotation::Unroll, true});
                inner_rvar_loops.push_back(ri);
                inner_rvar_loops.push_back(ro);
                unrolled_rvar_product *= rf;
            } else if (r == 0 && rv.extent_est >= 16 && cpu_cfg.unroll_x > 1 && unrolled_rvar_product == 1) {
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv.var, ro, ri, 2, TailStrategy::GuardWithIf, true});
                st.bindings.push_back({ri, LoopAnnotation::Unroll, true});
                inner_rvar_loops.push_back(ri);
                inner_rvar_loops.push_back(ro);
                unrolled_rvar_product *= 2;
            } else {
                inner_rvar_loops.push_back(rv.var);
            }
        }
    }

    if (!xi_var.empty()) {
        st.reorder_vars.push_back(xi_var);
    }
    if (!xoi_var.empty()) {
        st.reorder_vars.push_back(xoi_var);
    }
    if (commute_x_inside_rvars && !xo_var.empty()) {
        st.reorder_vars.push_back(xo_var);
    }
    if (yi_is_unrolled) {
        st.reorder_vars.push_back(yi_var);
    }
    if (!ci_var.empty()) {
        st.reorder_vars.push_back(ci_var);
    }
    for (const std::string &rv_name : inner_rvar_loops) {
        st.reorder_vars.push_back(rv_name);
    }
    if (!xti_var.empty()) {
        st.reorder_vars.push_back(xti_var);
    }
    if (!yi_var.empty() && !yi_is_unrolled) {
        st.reorder_vars.push_back(yi_var);
    }

    // When `outer_rvar_loops` are exposed (`s_dom` or `ro`), keep tile-local pure loops inside
    // `outer_rvar_loops` so producers attached at `outer_rvar_loops` evaluate once per 2D tile.
    auto append_remaining_pures = [&](std::vector<std::string> *also_collect) {
        for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
            if (static_cast<size_t>(i) == vec_dim_idx || i == y_dim_idx ||
                (has_split_dim2 && i == z_dim_idx)) {
                continue;
            }
            if (also_collect != nullptr) {
                also_collect->push_back(dims.pure_dims[i].var);
            }
            st.reorder_vars.push_back(dims.pure_dims[i].var);
        }
    };

    if (!outer_rvar_loops.empty() && !is_root) {
        if (!commute_x_inside_rvars && !xo_var.empty()) {
            st.reorder_vars.push_back(xo_var);
        }
        if (!yo_var.empty()) {
            st.reorder_vars.push_back(yo_var);
        }
        if (!co_var.empty()) {
            st.reorder_vars.push_back(co_var);
        }
        append_remaining_pures(nullptr);
        for (const std::string &rv_name : outer_rvar_loops) {
            st.reorder_vars.push_back(rv_name);
        }
        return;
    }

    if (!outer_rvar_loops.empty() && is_root) {
        if (!use_outer_2d_tile_x && !commute_x_inside_rvars && !xo_var.empty()) {
            st.reorder_vars.push_back(xo_var);
        }
        if (!co_var.empty()) {
            st.reorder_vars.push_back(co_var);
        }
        for (const std::string &rv_name : outer_rvar_loops) {
            st.reorder_vars.push_back(rv_name);
        }
    } else {
        if (!commute_x_inside_rvars && !xo_var.empty()) {
            st.reorder_vars.push_back(xo_var);
        }
        if (!co_var.empty()) {
            st.reorder_vars.push_back(co_var);
        }
    }

    std::vector<std::string> outer_pures;
    if (!outer_rvar_loops.empty() && use_outer_2d_tile_x) {
        outer_pures.push_back(xo_var);
        st.reorder_vars.push_back(xo_var);
    }
    if (!yo_var.empty()) {
        outer_pures.push_back(yo_var);
        st.reorder_vars.push_back(yo_var);
    }
    append_remaining_pures(&outer_pures);

    if (is_root && eff_threads > 1) {
        if (outer_pures.size() >= 2 && cpu_cfg.fuse_outer_parallel) {
            std::string par_var = make_unique_var("pg_par", used_vars);
            st.fuses.push_back({outer_pures[outer_pures.size() - 2], outer_pures.back(), par_var});
            st.bindings.push_back({par_var, LoopAnnotation::Parallel, false});
        } else if (!outer_pures.empty()) {
            st.bindings.push_back({outer_pures.back(), LoopAnnotation::Parallel, false});
        } else if (dx.extent_est >= (std::max)(2, v_lanes) * 2) {
            st.bindings.push_back({xo_var, LoopAnnotation::Parallel, false});
        }
    }
}

}  // namespace

void apply_rule3_rdom_decomposition(FuncScheduleSpec &spec,
                                    const FuncNode &node,
                                    const TraceReport *trace,
                                    const Target &target,
                                    const HardwareProfile &hw,
                                    const CPUCandidateConfig &cpu_cfg,
                                    const GPUCandidateConfig &gpu_cfg,
                                    const GrammarTuningConfig &gtune,
                                    const std::vector<int64_t> *compute_box_extents) {
    if (is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
        return;
    }

    const int n_stages = num_func_stages(node);
    if (n_stages <= 1) {
        return;
    }

    const int natural_v = natural_vector_lanes(node, target, hw);
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    std::set<std::string> base_used_vars = collect_all_func_var_names(node, trace);
    for (const StageScheduleSpec &existing_st : spec.stages) {
        for (const SplitDirective &sp : existing_st.splits) {
            base_used_vars.insert(sp.outer_var);
            base_used_vars.insert(sp.inner_var);
        }
        for (const FuseDirective &fd : existing_st.fuses) {
            base_used_vars.insert(fd.fused_var);
        }
    }

    for (int s_idx = 1; s_idx < n_stages; ++s_idx) {
        StageDimsInfo dims = extract_stage_dims(node, trace, s_idx);
        if (spec.placement != PlacementKind::ComputeRoot &&
            compute_box_extents != nullptr && !compute_box_extents->empty()) {
            for (DimBound &pd : dims.pure_dims) {
                for (size_t d = 0; d < node.root_bounds.size() && d < compute_box_extents->size(); ++d) {
                    if (pd.var == node.root_bounds[d].var) {
                        pd.extent_est = (std::min)(pd.extent_est,
                                                   (std::max)(int64_t{1}, (*compute_box_extents)[d]));
                        break;
                    }
                }
            }
        }
        const StageAnalysis *sa = find_stage_analysis(node, s_idx);
        const AssocCheckInfo assoc = check_update_associativity(node, s_idx);
        std::set<std::string> used_vars = base_used_vars;

        StageScheduleSpec st;
        st.stage_index = s_idx;

        const bool is_scatter = sa && sa->has_scatter_store;
        // Only cross-coordinate self-dependencies (`has_sequential_self_dep`, e.g., IIR scan
        // `f(x, ry) = a * f(x, ry - 1)`) require serializing the recurrence axis; pointwise
        // order-sensitive reductions (`!assoc.associative && !has_sequential_self_dep`) vectorize
        // and tile freely across independent pure coordinates while keeping `RVar` order intact.
        const bool is_seq_recurrence = sa && sa->has_sequential_self_dep;

        if (target.has_gpu_feature()) {
            apply_gpu_update_stage(st, spec, node, dims, compute_box_extents, sa, assoc,
                                   is_seq_recurrence, is_scatter, target, hw, gpu_cfg, gtune, used_vars);
        } else if (dims.rvars.empty()) {
            apply_cpu_pure_update_stage(st, spec, node, dims, sa, natural_v, eff_threads, used_vars);
        } else if (is_seq_recurrence) {
            apply_cpu_sequential_recurrence_stage(st, spec, node, dims, hw, natural_v, eff_threads, used_vars);
        } else {
            const int reg_unroll_cap = max_live_ssa_unroll(
                node, s_idx, hw, /*is_gpu=*/false, gtune.register_accum_utilization_cap);
            const bool deficit = has_cpu_parallelism_deficit(dims, is_scatter, natural_v, eff_threads);
            if (is_scatter) {
                apply_cpu_scatter_update_stage(
                    st, spec, node, dims, assoc, cpu_cfg, eff_threads, reg_unroll_cap, deficit, used_vars);
            } else {
                apply_cpu_associative_reduction_stage(
                    st, spec, node, dims, sa, assoc, cpu_cfg, hw, gtune, natural_v, eff_threads, deficit, used_vars);
            }
        }

        if (has_stage_directives(st)) {
            spec.stages.push_back(std::move(st));
        }
    }
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
