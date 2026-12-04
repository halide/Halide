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

        // CPU Update Stage Handling.
        const bool is_root = (spec.placement == PlacementKind::ComputeRoot);

        // Case 3A: Pure update stage (no RVars, e.g., boundary init or unrolled matrix-solve updates).
        if (dims.rvars.empty()) {
            if (!dims.pure_dims.empty()) {
                size_t vec_dim_idx = 0;
                for (size_t i = 0; i < dims.pure_dims.size(); ++i) {
                    if (dims.pure_dims[i].extent_est >= 4) {
                        vec_dim_idx = i;
                        break;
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
                for (size_t i = vec_dim_idx + 1; i < dims.pure_dims.size(); ++i) {
                    st.reorder_vars.push_back(dims.pure_dims[i].var);
                }
                if (is_root && eff_threads > 1 && node.estimated_root_points >= 512) {
                    const std::string &outer_v = st.reorder_vars.back();
                    st.bindings.push_back({outer_v, LoopAnnotation::Parallel, false});
                }
            }
            if (!st.splits.empty() || !st.reorder_vars.empty() || !st.bindings.empty()) {
                spec.stages.push_back(std::move(st));
            }
            continue;
        }

        // Case 3B: Sequential recurrence (e.g., causal/anti-causal IIR scan, prefix CDF).
        if (is_seq_recurrence) {
            if (!dims.pure_dims.empty()) {
                const DimBound &dx = dims.pure_dims[0];
                int v_lanes = effective_vector_lanes(natural_v, dx.extent_est);
                std::string xo_var = dx.var;
                std::string xi_var;
                if (v_lanes >= 2) {
                    xo_var = make_unique_var("pg_xo", used_vars);
                    xi_var = make_unique_var("pg_xi", used_vars);
                    st.splits.push_back({dx.var, xo_var, xi_var, v_lanes, TailStrategy::GuardWithIf, false});
                    st.bindings.push_back({xi_var, LoopAnnotation::Vectorize, false});
                }

                // Vectorize orthogonal pure dim innermost, run sequential RVars in exact order,
                // and keep outer strips/channels outermost for parallelization.
                if (!xi_var.empty()) {
                    st.reorder_vars.push_back(xi_var);
                }
                for (const DimBound &rv : dims.rvars) {
                    st.reorder_vars.push_back(rv.var);
                }
                st.reorder_vars.push_back(xo_var);
                for (size_t i = 1; i < dims.pure_dims.size(); ++i) {
                    st.reorder_vars.push_back(dims.pure_dims[i].var);
                }

                if (is_root && eff_threads > 1) {
                    int64_t xo_tasks = (dx.extent_est + (std::max)(1, v_lanes) - 1) / (std::max)(1, v_lanes);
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

        // Case 3C: Histogram / Scatter update stage.
        if (is_scatter) {
            const DimBound &outer_rv = dims.rvars.back();
            if (cpu_cfg.rdom_strategy == RDomStrategy::RFactorParallel &&
                is_root && assoc.associative && assoc.all_binary_self_update &&
                outer_rv.extent_est >= 32) {
                st.rfactor.enabled = true;
                st.rfactor.rvar_name = outer_rv.var;
                st.rfactor.outer_rvar_name = make_unique_var("pg_rfo", used_vars);
                st.rfactor.inner_rvar_name = make_unique_var("pg_rfi", used_vars);
                st.rfactor.helper_var_name = make_unique_var("pg_rf_u", used_vars);
                st.rfactor.factor = clamp_int(cpu_cfg.rfactor_split, 2, 16);
                st.rfactor.vectorize_intermediate = false;
                if (!dims.pure_dims.empty() && eff_threads > 1 && dims.pure_dims.back().extent_est >= 4) {
                    st.bindings.push_back({dims.pure_dims.back().var, LoopAnnotation::Parallel, false});
                }
                spec.stages.push_back(std::move(st));
                continue;
            }

            if (cpu_cfg.rdom_strategy == RDomStrategy::AtomicParallel &&
                is_root && dims.pure_dims.empty() && eff_threads > 1 &&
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
                st.reorder_vars.push_back(ri);
                st.reorder_vars.push_back(ro);
                st.bindings.push_back({ro, LoopAnnotation::Parallel, true});
                spec.stages.push_back(std::move(st));
                continue;
            }

            // Default scatter schedule: never vectorize scatter; unroll tiny channel dim innermost;
            // run RVars inside non-scattered spatial tile/row dims.
            int tiny_c = -1;
            for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
                if (dims.pure_dims[i].extent_est >= 2 && dims.pure_dims[i].extent_est <= 4) {
                    tiny_c = i;
                    break;
                }
            }
            std::string co_var;
            std::string ci_var;
            if (tiny_c >= 0) {
                int c_ext = static_cast<int>(dims.pure_dims[tiny_c].extent_est);
                co_var = make_unique_var("pg_co", used_vars);
                ci_var = make_unique_var("pg_ci", used_vars);
                st.splits.push_back({dims.pure_dims[tiny_c].var, co_var, ci_var, c_ext, TailStrategy::GuardWithIf, false});
                st.bindings.push_back({ci_var, LoopAnnotation::Unroll, false});
                st.reorder_vars.push_back(ci_var);
            }
            for (const DimBound &rv : dims.rvars) {
                st.reorder_vars.push_back(rv.var);
            }
            if (!co_var.empty()) {
                st.reorder_vars.push_back(co_var);
            }
            std::vector<std::string> outer_pures;
            for (int i = 0; i < static_cast<int>(dims.pure_dims.size()); ++i) {
                if (i != tiny_c) {
                    outer_pures.push_back(dims.pure_dims[i].var);
                    st.reorder_vars.push_back(dims.pure_dims[i].var);
                }
            }
            if (is_root && eff_threads > 1 && !outer_pures.empty()) {
                st.bindings.push_back({outer_pures.back(), LoopAnnotation::Parallel, false});
            }
            if (!st.splits.empty() || !st.reorder_vars.empty() || !st.bindings.empty()) {
                spec.stages.push_back(std::move(st));
            }
            continue;
        }

        // Case 3D: General / Associative Reductions (SmallReduction, LargeReduction, MatrixMultiply).
        int64_t total_rdom_extent = 1;
        for (const DimBound &rv : dims.rvars) {
            total_rdom_extent *= (std::max)(int64_t{1}, (std::min)(rv.extent_est, int64_t{1000000}));
        }

        const DimBound &outer_rv = dims.rvars.back();
        const bool large_assoc_rdom = assoc.associative && assoc.all_binary_self_update &&
                                      outer_rv.extent_est >= 16 &&
                                      (total_rdom_extent >= 32 || dims.pure_dims.empty());

        if (cpu_cfg.rdom_strategy == RDomStrategy::RFactorParallel && is_root && large_assoc_rdom) {
            int rf = cpu_cfg.rfactor_split > 1 ? cpu_cfg.rfactor_split : (std::max)(4, natural_v);
            rf = clamp_int(rf, 2, static_cast<int>((std::min)(outer_rv.extent_est, int64_t{32})));
            st.rfactor.enabled = true;
            st.rfactor.rvar_name = outer_rv.var;
            st.rfactor.outer_rvar_name = make_unique_var("pg_rfo", used_vars);
            st.rfactor.inner_rvar_name = make_unique_var("pg_rfi", used_vars);
            st.rfactor.helper_var_name = make_unique_var("pg_rf_u", used_vars);
            st.rfactor.factor = rf;
            st.rfactor.vectorize_intermediate = dims.pure_dims.empty();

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
        // Place vectorized pure xi (and register-unrolled xoi/yi) INSIDE unrolled/serial RVars.
        if (!dims.pure_dims.empty()) {
            const DimBound &dx = dims.pure_dims[0];
            int v_lanes = effective_vector_lanes(natural_v, dx.extent_est);
            int ux = (cpu_cfg.unroll_x > 1 && v_lanes >= 2 &&
                      dx.extent_est >= static_cast<int64_t>(v_lanes) * cpu_cfg.unroll_x) ?
                         cpu_cfg.unroll_x :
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

            std::string yo_var;
            std::string yi_var;
            if (dims.pure_dims.size() >= 2) {
                const DimBound &dy = dims.pure_dims[1];
                if (is_root && cpu_cfg.ty >= 2 && dy.extent_est > cpu_cfg.ty) {
                    yo_var = make_unique_var("pg_yo", used_vars);
                    yi_var = make_unique_var("pg_yi", used_vars);
                    st.splits.push_back({dy.var, yo_var, yi_var, cpu_cfg.ty, TailStrategy::GuardWithIf, false});
                    if (cpu_cfg.unroll_y && cpu_cfg.ty <= 4) {
                        st.bindings.push_back({yi_var, LoopAnnotation::Unroll, false});
                    }
                } else if (!is_root && cpu_cfg.unroll_y && dy.extent_est >= 2) {
                    int uy = static_cast<int>((std::min)(int64_t{4}, dy.extent_est));
                    yo_var = make_unique_var("pg_yo", used_vars);
                    yi_var = make_unique_var("pg_yi", used_vars);
                    st.splits.push_back({dy.var, yo_var, yi_var, uy, TailStrategy::GuardWithIf, false});
                    st.bindings.push_back({yi_var, LoopAnnotation::Unroll, false});
                } else {
                    yo_var = dy.var;
                }
            }

            // Split & unroll small RVars (e.g., 3x3 conv filter taps) or unroll-by-2 on large K loop.
            std::vector<std::string> ordered_rvar_loops;
            int unrolled_rvar_product = 1;
            for (size_t r = 0; r < dims.rvars.size(); ++r) {
                const DimBound &rv = dims.rvars[r];
                if (rv.extent_est >= 2 && rv.extent_est <= 5 && unrolled_rvar_product * rv.extent_est <= 16) {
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

            // Innermost-to-outermost: [xi, xoi, unrolled yi, rvars..., serial yi, xo, yo, extra_pure...].
            if (!xi_var.empty()) {
                st.reorder_vars.push_back(xi_var);
            }
            if (!xoi_var.empty()) {
                st.reorder_vars.push_back(xoi_var);
            }
            const bool yi_is_unrolled = !yi_var.empty() && cpu_cfg.unroll_y &&
                                        ((is_root && cpu_cfg.ty <= 4) || !is_root);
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
