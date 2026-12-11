#include "synthesis/Reduction.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "synthesis/CandidateConfig.h"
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

// Returns true when `st` contains any split, reorder, fuse, binding, atomic, or rfactor directive.
bool has_stage_directives(const StageScheduleSpec &st) {
    return !st.splits.empty() || !st.reorder_vars.empty() || !st.fuses.empty() ||
           !st.bindings.empty() || st.use_atomic || st.rfactor.enabled;
}

}  // namespace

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
                                       const GrammarConfig &gtune,
                                       std::set<std::string> &used_vars,
                                       std::vector<std::string> &inner_rvars,
                                       std::vector<std::string> &outer_rvars,
                                       bool is_gpu) {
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
        std::vector<std::string> unrolled_rv;
        std::vector<std::string> serial_in_rv;
        const int sub_unroll = (is_gpu && dims.rvars.size() >= 2) ? 2 : 4;
        for (int i = 0; i < static_cast<int>(dims.rvars.size()); ++i) {
            const DimBound &rv = dims.rvars[i];
            if (i == split_cand) {
                std::string ro = make_unique_var("pg_ro", used_vars);
                std::string ri = make_unique_var("pg_ri", used_vars);
                st.splits.push_back({rv.var, ro, ri, eff_chunk, TailStrategy::GuardWithIf, true});
                if (unroll_small_inner &&
                    (eff_chunk <= gtune.max_register_tile_dim ||
                     (is_gpu && dims.rvars.size() == 1 && eff_chunk <= 32))) {
                    st.bindings.push_back({ri, LoopAnnotation::Unroll, true});
                    unrolled_rv.push_back(ri);
                } else if (unroll_small_inner && eff_chunk >= sub_unroll * 2 && (eff_chunk % sub_unroll) == 0) {
                    // Law 3: Unroll inner sub-chunk inside `pg_ri` (ordered inside all serial RVars!)
                    // so register contractions pipeline shared-memory loads without cloning `pg_rio`.
                    const auto [rio, rii] = split_and_unroll(st, ri, sub_unroll, "pg_rio", "pg_rii", used_vars, /*is_rvar=*/true);
                    unrolled_rv.push_back(rii);
                    serial_in_rv.push_back(rio);
                } else {
                    serial_in_rv.push_back(ri);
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
                    unrolled_rv.push_back(ri);
                } else {
                    serial_in_rv.push_back(ri);
                }
                serial_in_rv.push_back(ro);
            } else {
                serial_in_rv.push_back(rv.var);
            }
        }
        inner_rvars.insert(inner_rvars.end(), unrolled_rv.begin(), unrolled_rv.end());
        inner_rvars.insert(inner_rvars.end(), serial_in_rv.begin(), serial_in_rv.end());
        return;
    }

    for (const DimBound &rv : dims.rvars) {
        outer_rvars.push_back(rv.var);
    }
}

// Per-stage inputs shared by the GPU update-stage schedulers below.

void apply_rdom_decomposition(FuncScheduleSpec &spec,
                              const FuncNode &node,
                              const TraceReport *trace,
                              const Target &target,
                              const HardwareProfile &hw,
                              const CPUCandidateConfig &cpu_cfg,
                              const GPUCandidateConfig &gpu_cfg,
                              const GrammarConfig &gtune,
                              const std::vector<int64_t> *compute_box_extents) {
    if (is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
        return;
    }

    const int n_stages = num_func_stages(node);
    if (n_stages <= 1) {
        return;
    }

    const int natural_v = natural_vector_lanes(node, hw);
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

        const HardwareCapabilities target_caps = HardwareCapabilities::from_target(target);
        if (target_caps.is_gpu) {
            apply_gpu_update_stage(st, spec, node, dims, compute_box_extents, sa, assoc,
                                   is_seq_recurrence, is_scatter, target, hw, gpu_cfg, gtune, used_vars);
        } else {
            apply_cpu_update_stage(
                st, spec, node, s_idx, dims, sa, assoc, is_seq_recurrence, is_scatter,
                cpu_cfg, target, hw, gtune, natural_v, eff_threads, used_vars);
        }

        if (has_stage_directives(st)) {
            spec.stages.push_back(std::move(st));
        }
    }
}

namespace {

int nearest_rvar_divisor(int64_t extent, int target) {
    if (extent <= 1 || target <= 0) {
        return 0;
    }
    const int lo = (std::max)(1, target / 2);
    const int hi = static_cast<int>((std::min)(extent, static_cast<int64_t>(target) * 2));
    int best = 0;
    int best_dist = std::numeric_limits<int>::max();
    if (hi >= lo && (hi - lo) <= 256) {
        for (int d = lo; d <= hi; ++d) {
            if (extent % d == 0) {
                const int dist = std::abs(d - target);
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

std::vector<int> synthesize_rfactor_splits(int64_t rvar_extent,
                                           int64_t pure_parallelism,
                                           int64_t target_parallelism,
                                           int natural_v) {
    const int max_rf = static_cast<int>((std::min)(int64_t{64}, (std::max)(int64_t{2}, rvar_extent)));
    if (rvar_extent < 4) {
        return {};
    }
    const int64_t deficit = (target_parallelism + (std::max)(int64_t{1}, pure_parallelism) - 1) /
                            (std::max)(int64_t{1}, pure_parallelism);
    const int target_rf = clamp_int(static_cast<int>(deficit), 2, max_rf);

    std::set<int> cands;
    int div = nearest_rvar_divisor(rvar_extent, target_rf);
    if (div >= 2 && div <= max_rf) {
        cands.insert(div);
    }
    cands.insert(clamp_int(next_power_of_two_int(target_rf), 2, max_rf));
    if (natural_v >= 2 && natural_v <= max_rf) {
        cands.insert(natural_v);
    }
    return std::vector<int>(cands.begin(), cands.end());
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
