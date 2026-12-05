#include "RuleReduction.h"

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
// Rule 3: Reduction (RDom) & Update Stage Decomposition
// -----------------------------------------------------------------------------
void apply_rule3_rdom_decomposition(FuncScheduleSpec &spec,
                                    const FuncNode &node,
                                    const TraceReport *trace,
                                    const Target &target,
                                    const HardwareProfile &hw,
                                    const CPUCandidateConfig &cpu_cfg,
                                    const GPUCandidateConfig &gpu_cfg) {
    if (is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
        return;
    }

    int n_stages = num_func_stages(node);
    if (n_stages <= 1) {
        return;
    }

    const int natural_v = natural_vector_lanes(node, target, hw);
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    std::set<std::string> base_used_vars = collect_all_func_var_names(node, trace);

    for (int s_idx = 1; s_idx < n_stages; ++s_idx) {
        StageDimsInfo dims = extract_stage_dims(node, trace, s_idx);
        const StageAnalysis *sa = find_stage_analysis(node, s_idx);
        AssocCheckInfo assoc = check_update_associativity(node, s_idx);
        std::set<std::string> used_vars = base_used_vars;

        StageScheduleSpec st;
        st.stage_index = s_idx;

        const bool is_seq_recurrence = (sa && (sa->has_sequential_self_dep ||
                                               sa->motif == StageMotif::SequentialRecurrence)) ||
                                       (!dims.rvars.empty() && !assoc.associative &&
                                        !(sa && (sa->has_scatter_store || sa->motif == StageMotif::HistogramScatter)));
        const bool is_scatter = sa && (sa->has_scatter_store || sa->motif == StageMotif::HistogramScatter);

        // GPU Update Stage Handling.
        if (target.has_gpu_feature()) {
            const int max_threads = (std::max)(32, hw.gpu.max_threads_per_threadgroup > 0 ?
                                                       hw.gpu.max_threads_per_threadgroup :
                                                       256);
            const int warp = (std::max)(16, hw.gpu.warp_or_simdgroup_width > 0 ?
                                                hw.gpu.warp_or_simdgroup_width :
                                                32);

            if (spec.placement == PlacementKind::ComputeRoot) {
                if (!dims.pure_dims.empty()) {
                    if (dims.pure_dims.size() == 1) {
                        int b1 = clamp_int(gpu_cfg.bx * gpu_cfg.by, warp, (std::min)(max_threads, 256));
                        std::string bx_var = make_unique_var("pg_bx", used_vars);
                        std::string tx_var = make_unique_var("pg_tx", used_vars);
                        st.splits.push_back({dims.pure_dims[0].var, bx_var, tx_var, b1, TailStrategy::GuardWithIf, false});
                        for (const DimBound &rv : dims.rvars) {
                            st.reorder_vars.push_back(rv.var);
                        }
                        st.reorder_vars.push_back(tx_var);
                        st.reorder_vars.push_back(bx_var);
                        st.bindings.push_back({tx_var, LoopAnnotation::GPUThread, false});
                        st.bindings.push_back({bx_var, LoopAnnotation::GPUBlock, false});
                    } else {
                        int s0 = (dims.pure_dims.size() >= 3 && dims.pure_dims[0].extent_est <= 4) ? 1 : 0;
                        std::string ci_var;
                        std::string co_var;
                        if (s0 == 1) {
                            int c_ext = static_cast<int>((std::max)(int64_t{2}, dims.pure_dims[0].extent_est));
                            co_var = make_unique_var("pg_co", used_vars);
                            ci_var = make_unique_var("pg_ci", used_vars);
                            st.splits.push_back({dims.pure_dims[0].var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
                            st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
                        }
                        int bx = clamp_int(gpu_cfg.bx, 2, max_threads);
                        int by = clamp_int(gpu_cfg.by, 2, (std::max)(2, max_threads / bx));
                        while (bx * by > max_threads && by > 2) {
                            by /= 2;
                        }
                        std::string bx_var = make_unique_var("pg_bx", used_vars);
                        std::string tx_var = make_unique_var("pg_tx", used_vars);
                        std::string by_var = make_unique_var("pg_by", used_vars);
                        std::string ty_var = make_unique_var("pg_ty", used_vars);
                        st.splits.push_back({dims.pure_dims[s0].var, bx_var, tx_var, bx, TailStrategy::GuardWithIf, false});
                        st.splits.push_back({dims.pure_dims[s0 + 1].var, by_var, ty_var, by, TailStrategy::GuardWithIf, false});

                        if (!ci_var.empty()) {
                            st.reorder_vars.push_back(ci_var);
                        }
                        for (const DimBound &rv : dims.rvars) {
                            st.reorder_vars.push_back(rv.var);
                        }
                        if (!co_var.empty()) {
                            st.reorder_vars.push_back(co_var);
                        }
                        st.reorder_vars.push_back(tx_var);
                        st.reorder_vars.push_back(ty_var);
                        st.reorder_vars.push_back(bx_var);
                        st.reorder_vars.push_back(by_var);

                        std::vector<std::string> extra;
                        for (size_t i = static_cast<size_t>(s0 + 2); i < dims.pure_dims.size(); ++i) {
                            extra.push_back(dims.pure_dims[i].var);
                            st.reorder_vars.push_back(dims.pure_dims[i].var);
                        }

                        st.bindings.push_back({tx_var, LoopAnnotation::GPUThread, false});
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
                    }
                } else if (!dims.rvars.empty() && !is_seq_recurrence) {
                    // 0-pure-dim GPU update stage: atomic or rfactor when associative & commutative.
                    Type out_t = widest_output_type(node);
                    const bool gpu_atomic_ok = assoc.associative && assoc.commutative && !assoc.lhs_self_referential &&
                                               node.num_tuple_elements == 1 &&
                                               ((out_t.is_int() || out_t.is_uint() || out_t.is_float()) && out_t.bits() == 32);
                    const DimBound &rv0 = dims.rvars.back();
                    if (gpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel && gpu_atomic_ok && rv0.extent_est >= 32) {
                        st.use_atomic = true;
                        int b1 = clamp_int(warp * 4, warp, (std::min)(max_threads, 256));
                        std::string ro = make_unique_var("pg_ro", used_vars);
                        std::string ri = make_unique_var("pg_ri", used_vars);
                        st.splits.push_back({rv0.var, ro, ri, b1, TailStrategy::GuardWithIf, true});
                        for (size_t i = 0; i + 1 < dims.rvars.size(); ++i) {
                            st.reorder_vars.push_back(dims.rvars[i].var);
                        }
                        st.reorder_vars.push_back(ri);
                        st.reorder_vars.push_back(ro);
                        st.bindings.push_back({ri, LoopAnnotation::GPUThread, true});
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
                }
            } else if (spec.memory_type == MemoryType::GPUShared && !dims.pure_dims.empty() && !is_seq_recurrence) {
                int bx = clamp_int(gpu_cfg.bx, 2, max_threads);
                int by = clamp_int(gpu_cfg.by, 2, (std::max)(2, max_threads / bx));
                while (bx * by > max_threads && by > 2) {
                    by /= 2;
                }
                if (dims.pure_dims.size() == 1) {
                    int b1 = clamp_int(bx * by, warp, (std::min)(max_threads, 256));
                    std::string pxo = make_unique_var("pg_uxo", used_vars);
                    std::string pxi = make_unique_var("pg_uxi", used_vars);
                    st.splits.push_back({dims.pure_dims[0].var, pxo, pxi, b1, TailStrategy::GuardWithIf, false});
                    for (const DimBound &rv : dims.rvars) {
                        st.reorder_vars.push_back(rv.var);
                    }
                    st.reorder_vars.push_back(pxo);
                    st.reorder_vars.push_back(pxi);
                    st.bindings.push_back({pxi, LoopAnnotation::GPUThread, false});
                } else {
                    int s0 = (dims.pure_dims.size() >= 3 && dims.pure_dims[0].extent_est <= 4) ? 1 : 0;
                    std::string pxo = make_unique_var("pg_uxo", used_vars);
                    std::string pxi = make_unique_var("pg_uxi", used_vars);
                    std::string pyo = make_unique_var("pg_uyo", used_vars);
                    std::string pyi = make_unique_var("pg_uyi", used_vars);
                    st.splits.push_back({dims.pure_dims[s0].var, pxo, pxi, bx, TailStrategy::GuardWithIf, false});
                    st.splits.push_back({dims.pure_dims[s0 + 1].var, pyo, pyi, by, TailStrategy::GuardWithIf, false});
                    if (s0 == 1) {
                        st.reorder_vars.push_back(dims.pure_dims[0].var);
                    }
                    for (const DimBound &rv : dims.rvars) {
                        st.reorder_vars.push_back(rv.var);
                    }
                    st.reorder_vars.push_back(pxo);
                    st.reorder_vars.push_back(pyo);
                    for (size_t i = static_cast<size_t>(s0 + 2); i < dims.pure_dims.size(); ++i) {
                        st.reorder_vars.push_back(dims.pure_dims[i].var);
                    }
                    st.reorder_vars.push_back(pxi);
                    st.reorder_vars.push_back(pyi);
                    st.bindings.push_back({pxi, LoopAnnotation::GPUThread, false});
                    st.bindings.push_back({pyi, LoopAnnotation::GPUThread, false});
                }
            }

            if (!st.splits.empty() || !st.reorder_vars.empty() || !st.bindings.empty() ||
                st.use_atomic || st.rfactor.enabled) {
                spec.stages.push_back(std::move(st));
            }
            continue;
        }

        // CPU Update Stage Handling: Stride-1 Discovery, Cache-Line False-Sharing Guard, & Parallelism-Deficit .rfactor().
        const bool is_root = (spec.placement == PlacementKind::ComputeRoot);
        const int reg_unroll_cap = max_live_ssa_unroll(node, s_idx, hw, /*is_gpu=*/false);
        const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
        const int cache_line_elems = (std::max)(natural_v, (hw.cache_hierarchy.cache_line_bytes > 0 ? hw.cache_hierarchy.cache_line_bytes : 64) / elem_bytes);

        // Case 3A: Pure update stage (no RVars, e.g., boundary init or algebraic Cholesky updates).
        if (dims.rvars.empty()) {
            if (!dims.pure_dims.empty()) {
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
                int v_lanes = effective_vector_lanes(natural_v, dx.extent_est);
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
                if (is_root && eff_threads > 1 && node.estimated_root_points >= 4096) {
                    if (outer_pures.size() >= 2 &&
                        dims.pure_dims.back().extent_est < 2 * eff_threads) {
                        std::string par_var = make_unique_var("pg_par", used_vars);
                        st.fuses.push_back({outer_pures[outer_pures.size() - 2], outer_pures.back(), par_var});
                        st.bindings.push_back({par_var, LoopAnnotation::Parallel, false});
                    } else if (!outer_pures.empty() && dims.pure_dims.back().extent_est >= 2) {
                        st.bindings.push_back({outer_pures.back(), LoopAnnotation::Parallel, false});
                    }
                }
            }
            if (!st.splits.empty() || !st.reorder_vars.empty() || !st.fuses.empty() || !st.bindings.empty()) {
                spec.stages.push_back(std::move(st));
            }
            continue;
        }

        // Case 3B: Non-associative sequential recurrence (e.g., causal/anti-causal IIR, log-cascade scan).
        // When parallelizing across an orthogonal pure axis `dx` at `ComputeRoot`, split `dx` into
        // multiples of `2 * cache_line_elems` (128 B) so concurrent threads never false-share cache lines.
        if (is_seq_recurrence) {
            if (!dims.pure_dims.empty()) {
                const DimBound &dx = dims.pure_dims[0];
                int v_lanes = effective_vector_lanes(natural_v, dx.extent_est);
                std::string xo_var = dx.var;
                std::string xti_var;
                std::string xi_var;
                int strip_elems = v_lanes;

                if (v_lanes >= 2) {
                    xo_var = make_unique_var("pg_xo", used_vars);
                    xi_var = make_unique_var("pg_xi", used_vars);
                    int safe_cl_strip = (std::max)(v_lanes, cache_line_elems * 2);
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
                    int64_t xo_tasks = (dx.extent_est + (std::max)(1, strip_elems) - 1) / (std::max)(1, strip_elems);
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
            if (!st.splits.empty() || !st.reorder_vars.empty() || !st.fuses.empty() || !st.bindings.empty()) {
                spec.stages.push_back(std::move(st));
            }
            continue;
        }

        // Parallelism-Deficit check: compute outer parallel tasks available from pure dimensions
        // AFTER reserving `natural_v` SIMD lanes on `pure_dims[0]` (for non-scatter updates).
        int64_t outer_pure_tasks = 1;
        if (!dims.pure_dims.empty()) {
            if (is_scatter) {
                for (const DimBound &pd : dims.pure_dims) {
                    outer_pure_tasks = (std::min)(int64_t{1} << 30, outer_pure_tasks * (std::max)(int64_t{1}, pd.extent_est));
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
        const bool has_parallelism_deficit = (outer_pure_tasks < 2 * static_cast<int64_t>(eff_threads));

        // Case 3C: Histogram / Scatter update stage.
        if (is_scatter) {
            const DimBound &outer_rv = dims.rvars.back();
            if (cpu_cfg.rdom_strategy == RDomStrategy::RFactorParallel &&
                is_root && has_parallelism_deficit &&
                assoc.associative && assoc.all_binary_self_update &&
                outer_rv.extent_est >= 16) {
                int num_slices = clamp_int(cpu_cfg.rfactor_split, 2, 16);
                int chunk = clamp_int(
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
                spec.stages.push_back(std::move(st));
                continue;
            }

            if (cpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel &&
                is_root && (dims.pure_dims.empty() || has_parallelism_deficit) && eff_threads > 1 &&
                assoc.associative && assoc.commutative && !assoc.lhs_self_referential &&
                outer_rv.extent_est >= 64) {
                st.use_atomic = true;
                int chunk = clamp_int(static_cast<int>(outer_rv.extent_est / (eff_threads * 4)), 16, 256);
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
                spec.stages.push_back(std::move(st));
                continue;
            }

            // Default scatter schedule: permute bounded pure axes inside RVars when selected so shared
            // coordinate/input expressions CSE across bins/channels, and fuse outer independent spatial axes.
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
            std::string ci_var;
            std::string serial_inner_p;
            if (inner_p >= 0) {
                int p_ext = static_cast<int>(dims.pure_dims[inner_p].extent_est);
                if (p_ext <= reg_unroll_cap) {
                    co_var = make_unique_var("pg_co", used_vars);
                    ci_var = make_unique_var("pg_ci", used_vars);
                    st.splits.push_back({dims.pure_dims[inner_p].var, co_var, ci_var, p_ext, TailStrategy::GuardWithIf, false});
                    st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
                    st.reorder_vars.push_back(ci_var);
                } else {
                    serial_inner_p = dims.pure_dims[inner_p].var;
                    st.reorder_vars.push_back(serial_inner_p);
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
            if (!st.splits.empty() || !st.reorder_vars.empty() || !st.fuses.empty() || !st.bindings.empty()) {
                spec.stages.push_back(std::move(st));
            }
            continue;
        }

        // Case 3D: Associative Reductions — Parallelism-Deficit `.rfactor()` & Live-SSA Register Blocking.
        // Select longest associative RVar r* (any RVar if commutative, else outermost RVar).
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
                // 0D dot-product reduction: preserve `outer_rvar` with extent `rfactor_split` (SIMD width).
                int slices = clamp_int(cpu_cfg.rfactor_split > 1 ? cpu_cfg.rfactor_split : natural_v,
                                       2, static_cast<int>((std::min)(target_rv.extent_est, int64_t{32})));
                chunk = clamp_int(
                    static_cast<int>((target_rv.extent_est + slices - 1) / slices),
                    1, static_cast<int>(target_rv.extent_est));
                if (chunk < 2 && target_rv.extent_est >= 4) {
                    chunk = 2;
                }
            } else {
                // Multi-core parallel reduction: split `target_rv` into `num_slices` chunks.
                int slices = clamp_int(cpu_cfg.rfactor_split > 1 ? cpu_cfg.rfactor_split : eff_threads,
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
                int v_lanes = effective_vector_lanes(natural_v, dx.extent_est);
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
            spec.stages.push_back(std::move(st));
            continue;
        }

        // Accumulator-in-Register Reduction Schedule:
        // Place vectorized pure xi (and Live-SSA-bounded xoi/yi) INSIDE RVars.
        if (!dims.pure_dims.empty()) {
            const DimBound &dx = dims.pure_dims[0];
            int v_lanes = effective_vector_lanes(natural_v, dx.extent_est);
            int ux = (cpu_cfg.unroll_x > 1 && v_lanes >= 2 &&
                      dx.extent_est >= static_cast<int64_t>(v_lanes) * cpu_cfg.unroll_x) ?
                         (std::min)(cpu_cfg.unroll_x, reg_unroll_cap) :
                         1;

            std::string xo_var = dx.var;
            std::string xi_var;
            std::string xoi_var;
            if (v_lanes >= 2) {
                xo_var = make_unique_var("pg_xo", used_vars);
                xi_var = make_unique_var("pg_xi", used_vars);
                if (ux > 1) {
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

            const int rem_reg_unroll = (std::max)(1, reg_unroll_cap / ux);
            std::string yo_var;
            std::string yi_var;
            bool yi_is_unrolled = false;
            if (dims.pure_dims.size() >= 2) {
                const DimBound &dy = dims.pure_dims[1];
                if (is_root && cpu_cfg.tile_y >= 2 && dy.extent_est > cpu_cfg.tile_y) {
                    yo_var = make_unique_var("pg_yo", used_vars);
                    yi_var = make_unique_var("pg_yi", used_vars);
                    st.splits.push_back({dy.var, yo_var, yi_var, cpu_cfg.tile_y, TailStrategy::GuardWithIf, false});
                    if (cpu_cfg.unroll_y > 1 && cpu_cfg.tile_y <= rem_reg_unroll) {
                        st.bindings.push_back({yi_var, LoopAnnotation::Unroll, false});
                        yi_is_unrolled = true;
                    }
                } else if (!is_root && cpu_cfg.unroll_y > 1 && dy.extent_est >= 2 && rem_reg_unroll >= 2) {
                    int uy = static_cast<int>((std::min)(static_cast<int64_t>(rem_reg_unroll), dy.extent_est));
                    yo_var = make_unique_var("pg_yo", used_vars);
                    yi_var = make_unique_var("pg_yi", used_vars);
                    st.splits.push_back({dy.var, yo_var, yi_var, uy, TailStrategy::GuardWithIf, false});
                    st.bindings.push_back({yi_var, LoopAnnotation::Unroll, false});
                    yi_is_unrolled = true;
                } else {
                    yo_var = dy.var;
                }
            }

            // Unroll constant-extent RVars whose product fits within `max_rvar_unroll = 16`
            // (accumulating into the same live output registers without register explosion).
            std::vector<std::string> ordered_rvar_loops;
            int unrolled_rvar_product = 1;
            for (size_t r = 0; r < dims.rvars.size(); ++r) {
                const DimBound &rv = dims.rvars[r];
                if (rv.is_constant && rv.extent_est >= 2 && rv.extent_est <= 5 &&
                    unrolled_rvar_product * rv.extent_est <= 16) {
                    int rf = static_cast<int>(rv.extent_est);
                    std::string ro = make_unique_var("pg_ro", used_vars);
                    std::string ri = make_unique_var("pg_ri", used_vars);
                    st.splits.push_back({rv.var, ro, ri, rf, TailStrategy::GuardWithIf, true});
                    st.bindings.push_back({ri, LoopAnnotation::Unroll, true});
                    ordered_rvar_loops.push_back(ri);
                    ordered_rvar_loops.push_back(ro);
                    unrolled_rvar_product *= rf;
                } else if (r == 0 && rv.extent_est >= 16 && cpu_cfg.unroll_x > 1 && unrolled_rvar_product == 1) {
                    std::string ro = make_unique_var("pg_ro", used_vars);
                    std::string ri = make_unique_var("pg_ri", used_vars);
                    st.splits.push_back({rv.var, ro, ri, 2, TailStrategy::GuardWithIf, true});
                    st.bindings.push_back({ri, LoopAnnotation::Unroll, true});
                    ordered_rvar_loops.push_back(ri);
                    ordered_rvar_loops.push_back(ro);
                    unrolled_rvar_product *= 2;
                } else {
                    ordered_rvar_loops.push_back(rv.var);
                }
            }

            if (!xi_var.empty()) {
                st.reorder_vars.push_back(xi_var);
            }
            if (!xoi_var.empty()) {
                st.reorder_vars.push_back(xoi_var);
            }
            if (yi_is_unrolled) {
                st.reorder_vars.push_back(yi_var);
            }
            for (const std::string &rv_name : ordered_rvar_loops) {
                st.reorder_vars.push_back(rv_name);
            }
            if (!yi_var.empty() && !yi_is_unrolled) {
                st.reorder_vars.push_back(yi_var);
            }
            st.reorder_vars.push_back(xo_var);

            std::vector<std::string> outer_pures;
            if (!yo_var.empty()) {
                outer_pures.push_back(yo_var);
                st.reorder_vars.push_back(yo_var);
            }
            for (size_t i = 2; i < dims.pure_dims.size(); ++i) {
                outer_pures.push_back(dims.pure_dims[i].var);
                st.reorder_vars.push_back(dims.pure_dims[i].var);
            }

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

        if (!st.splits.empty() || !st.reorder_vars.empty() || !st.fuses.empty() || !st.bindings.empty()) {
            spec.stages.push_back(std::move(st));
        }
    }
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
