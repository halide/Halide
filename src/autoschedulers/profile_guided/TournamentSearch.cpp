#include "TournamentSearch.h"

#include "ASLog.h"
#include "Candidates.h"
#include "HardwareModel.h"
#include "Legality.h"
#include "Pruner.h"
#include "SandboxedRunner.h"
#include "SearchPipeline.h"
#include "SurrogateModel.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

bool can_execute_target_locally(const Target &target) {
    return can_host_jit_execute(target);
}

struct PreparedSeedState {
    std::optional<ScheduleTree> working_seed;
    ScheduleTree baseline;
    std::map<std::string, FuncProfileMetrics> seed_metrics;
    double seed_wall_ns = std::numeric_limits<double>::infinity();
};

double estimate_total_roofline_ns(const ScheduleTree &tree) {
    double sum = 0.0;
    for (const FuncScheduleSpec &spec : tree.funcs) {
        if (spec.placement != PlacementKind::ComputeInline) {
            sum += spec.est_roofline_ns;
        }
    }
    return sum;
}

std::vector<Subgraph> build_effective_subgraphs(const FuncGraphInfo &dag) {
    if (!dag.subgraphs.empty()) {
        return dag.subgraphs;
    }
    Subgraph sg;
    sg.id = 0;
    for (int i = 0; i < static_cast<int>(dag.nodes.size()); ++i) {
        sg.func_indices.push_back(i);
        if (dag.nodes[i].is_output || dag.nodes[i].is_structural_cut) {
            sg.root_cut_func_indices.push_back(i);
        }
    }
    return {sg};
}

ScheduleTree graft_or_single(const FuncGraphInfo &dag, const std::vector<ScheduleTree> &per_sg) {
    if (per_sg.empty()) {
        return ScheduleTree{};
    }
    if (dag.subgraphs.empty()) {
        return per_sg[0];
    }
    return graft_subgraph_schedules(dag, per_sg);
}

void record_surrogate_observations(SurrogateModel &surrogate,
                                   const ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
                                   const CandidateRunResult &res,
                                   const HardwareProfile &hw) {
    for (const FuncNode &node : dag.nodes) {
        const FuncScheduleSpec *spec = candidate.find_func(node.name);
        auto mit = res.func_metrics.find(node.name);
        if (spec != nullptr && mit != res.func_metrics.end() && mit->second.time_ns > 0.0) {
            const double y_ns = mit->second.time_ns + mit->second.device_copy_time_ns;
            const auto coords = SurrogateModel::extract_numeric_coords(*spec);
            surrogate.add_observation(
                SurrogateModel::extract_features(*spec, node, &mit->second, hw),
                y_ns,
                node.name,
                &coords);
        }
    }
}

// Resolves `ScheduleMode::Auto` into `Full`, `Partial`, or `Refine` based on how many
// non-trivial stages and outputs were already scheduled in `lifted_schedule`.
ScheduleMode resolve_effective_schedule_mode(const Options &options,
                                             const FuncGraphInfo &dag,
                                             const ScheduleTree *lifted_schedule,
                                             int num_lifted_touched,
                                             int num_nontrivial_funcs) {
    if (options.schedule_mode != ScheduleMode::Auto) {
        return options.schedule_mode;
    }
    if (lifted_schedule == nullptr || num_lifted_touched <= 0) {
        return ScheduleMode::Full;
    }

    for (const FuncNode &fn : dag.nodes) {
        if (!fn.is_output) {
            continue;
        }
        const FuncScheduleSpec *ls = lifted_schedule->find_func(fn.name);
        if (!ls || !ls->has_lock(ScheduleLock::Stages)) {
            return ScheduleMode::Partial;
        }
    }

    if (num_nontrivial_funcs <= 0 || num_lifted_touched >= num_nontrivial_funcs) {
        return ScheduleMode::Refine;
    }
    return ScheduleMode::Partial;
}

// Freezes cold stages (`< refine_freeze_share` of total profiled time) with `ScheduleLock::All`
// on `working_seed` while unlocking hot bottleneck stages and their same-subgraph producers;
// returns the count of unlocked stages.
size_t freeze_cold_stages_for_refinement(ScheduleTree &working_seed,
                                         const FuncGraphInfo &dag,
                                         const std::map<std::string, FuncProfileMetrics> &seed_metrics,
                                         const SearchTuningConfig &stune) {
    struct StageCost {
        int idx = 0;
        double ns = 0.0;
    };
    double total_prof_ns = 0.0;
    std::vector<StageCost> costs;
    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        const FuncNode &fn = dag.nodes[i];
        if (fn.is_extern) {
            continue;
        }
        double c_ns = 0.0;
        auto mit = seed_metrics.find(fn.name);
        if (mit != seed_metrics.end()) {
            c_ns = mit->second.time_ns + mit->second.device_copy_time_ns;
        }
        total_prof_ns += c_ns;
        costs.push_back(StageCost{static_cast<int>(i), c_ns});
    }
    std::stable_sort(costs.begin(), costs.end(),
                     [](const StageCost &a, const StageCost &b) { return a.ns > b.ns; });

    std::set<int> hot_unlocked;
    const size_t top_b = (std::min)(static_cast<size_t>((std::max)(1, stune.nnls_top_bottlenecks)), costs.size());
    for (size_t bi = 0; bi < top_b; ++bi) {
        if (total_prof_ns > 0.0 &&
            costs[bi].ns < stune.refine_freeze_share * total_prof_ns &&
            bi > 0) {
            continue;
        }
        hot_unlocked.insert(costs[bi].idx);
        // Unlock immediate same-subgraph producers so fusion lattice moves remain open.
        for (const std::string &pname : dag.nodes[costs[bi].idx].producers) {
            const FuncNode *pn = dag.find_node(pname);
            if (pn != nullptr && pn->subgraph_id == dag.nodes[costs[bi].idx].subgraph_id && !pn->is_extern) {
                hot_unlocked.insert(pn->topo_index);
            }
        }
    }

    for (size_t i = 0; i < working_seed.funcs.size(); ++i) {
        if (dag.nodes[i].is_extern || !hot_unlocked.count(static_cast<int>(i))) {
            working_seed.funcs[i].lock_mask = ScheduleLock::All;
        } else {
            working_seed.funcs[i].lock_mask = ScheduleLock::None;
        }
    }
    return hot_unlocked.size();
}

// Prepares the lifted seed schedule and baseline `ScheduleTree` for `eff_mode`.
// In `Refine` mode, profiles and times the lifted seed (updating `surrogate` and `total_evals`)
// and freezes cold stages so Phase 2-4 focus solely on hot bottlenecks.
PreparedSeedState prepare_lifted_seed_and_freeze_cold_stages(const Pipeline &pipeline,
                                                             const FuncGraphInfo &dag,
                                                             const TraceReport &trace,
                                                             const Target &target,
                                                             const HardwareProfile &hw,
                                                             const Options &options,
                                                             ScheduleMode eff_mode,
                                                             const ScheduleTree *lifted_schedule,
                                                             int num_lifted_touched,
                                                             BudgetTimer &timer,
                                                             SurrogateModel &surrogate,
                                                             int &total_evals) {
    PreparedSeedState state;
    const bool has_matching_seed = (lifted_schedule != nullptr &&
                                    eff_mode != ScheduleMode::Full &&
                                    lifted_schedule->funcs.size() == dag.nodes.size());

    if (has_matching_seed) {
        state.working_seed = *lifted_schedule;

        if (eff_mode == ScheduleMode::Retarget) {
            // Preserve placement skeleton while unlocking stage splits/vectors/unrolls for new silicon.
            for (FuncScheduleSpec &fs : state.working_seed->funcs) {
                bool has_custom_race = false;
                for (const StageScheduleSpec &st : fs.stages) {
                    if (st.allow_race_conditions) {
                        has_custom_race = true;
                    }
                }
                if (!has_custom_race && fs.lock_mask != ScheduleLock::None) {
                    fs.lock_mask = ScheduleLock::Placement;
                    fs.stages.clear();
                }
            }
            aslog(1) << "ProfileGuided: mode=retarget (preserving placement skeleton across "
                     << num_lifted_touched << " funcs).\n";
        } else if (eff_mode == ScheduleMode::Refine) {
            apply_hardware_binding_and_legality(
                *state.working_seed, dag, trace.trace_succeeded ? &trace : nullptr,
                target, hw, options.tuning.grammar);

            if (can_execute_target_locally(target) || !options.exec_hook.empty()) {
                // Two evaluations follow, so neither may take more than half of what remains.
                const double seed_timeout = (std::min)(timer.remaining_sec() * 0.5,
                                                       (std::min)(15.0, (std::max)(3.0, timer.remaining_sec() * 0.25)));
                CandidateRunResult prof_res = evaluate_candidate(
                    pipeline, *state.working_seed, dag, target, hw, options,
                    /*collect_profile_counters=*/true, seed_timeout);
                ++total_evals;
                if (prof_res.succeeded) {
                    record_surrogate_observations(surrogate, *state.working_seed, dag, prof_res, hw);
                    state.seed_metrics = prof_res.func_metrics;
                }
                CandidateRunResult wall_res = evaluate_candidate(
                    pipeline, *state.working_seed, dag, target, hw, options,
                    /*collect_profile_counters=*/false, seed_timeout);
                ++total_evals;
                if (wall_res.succeeded && wall_res.wall_time_ns > 0.0) {
                    state.seed_wall_ns = wall_res.wall_time_ns;
                } else if (prof_res.succeeded && prof_res.wall_time_ns > 0.0) {
                    state.seed_wall_ns = prof_res.wall_time_ns;
                }
            }

            const size_t num_unlocked = freeze_cold_stages_for_refinement(
                *state.working_seed, dag, state.seed_metrics, options.tuning.search);
            aslog(1) << "ProfileGuided: mode=refine (seed wall_time="
                     << (std::isfinite(state.seed_wall_ns) ? (state.seed_wall_ns * 1e-6) : -1.0)
                     << " ms, unlocked " << num_unlocked << "/" << dag.nodes.size() << " hot stages).\n";
        } else if (eff_mode == ScheduleMode::Partial) {
            aslog(1) << "ProfileGuided: mode=partial (anchoring " << num_lifted_touched
                     << " user-scheduled stages).\n";
        }
    }

    const ScheduleTree *seed_ptr = state.working_seed.has_value() ? &(*state.working_seed) : nullptr;
    state.baseline = (eff_mode == ScheduleMode::Refine && lifted_schedule != nullptr &&
                      lifted_schedule->funcs.size() == dag.nodes.size()) ?
                         *lifted_schedule :
                         generate_baseline_schedule(dag, target, hw, options.tuning, seed_ptr);
    if (eff_mode == ScheduleMode::Refine) {
        apply_hardware_binding_and_legality(
            state.baseline, dag, trace.trace_succeeded ? &trace : nullptr,
            target, hw, options.tuning.grammar);
    }
    return state;
}

// Phase 2: Enumerates and analytically prunes/ranks candidate ScheduleTrees per subgraph,
// falling back to `baseline` whenever a subgraph pool would otherwise be empty.
std::vector<std::vector<ScheduleTree>> build_subgraph_candidate_pools(
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    const Target &target,
    const HardwareProfile &hw,
    const Options &options,
    const ScheduleTree &baseline,
    int num_subgraphs,
    const ScheduleTree *locked_seed = nullptr,
    DecisionLog *dlog = nullptr) {
    std::vector<std::vector<ScheduleTree>> pools(static_cast<size_t>(num_subgraphs));
    const int raw_limit = (std::max)(options.num_candidates * 4, 64);
    if (dlog != nullptr) {
        dlog->subgraphs.assign(static_cast<size_t>(num_subgraphs), SubgraphSearchEntry{});
    }

    for (int s = 0; s < num_subgraphs; ++s) {
        const uint64_t sg_seed = options.seed ^ (static_cast<uint64_t>(s + 1) * 0x9e3779b97f4a7c15ULL);
        const int sg_nodes = (s < static_cast<int>(dag.subgraphs.size())) ?
                                 static_cast<int>(dag.subgraphs[static_cast<size_t>(s)].func_indices.size()) :
                                 8;
        const int sg_raw_limit =
            (num_subgraphs >= 8 && sg_nodes <= 4) ? (std::min)(raw_limit, 24) : raw_limit;
        std::vector<ScheduleTree> raw = enumerate_subgraph_candidates(
            dag, trace, s, target, hw, sg_raw_limit, sg_seed, options.tuning, locked_seed, &baseline);
        const size_t raw_count = raw.size();

        SubgraphPruneStats pstats;
        std::vector<ScheduleTree> ranked = filter_and_rank_candidates(
            std::move(raw), dag, trace, s, target, hw,
            options.num_candidates, options.memory_limit_bytes, options.tuning, &pstats);
        if (ranked.empty()) {
            ranked.push_back(baseline);
        }

        if (dlog != nullptr) {
            SubgraphSearchEntry &se = dlog->subgraphs[static_cast<size_t>(s)];
            se.subgraph_id = s;
            if (s < static_cast<int>(dag.subgraphs.size())) {
                for (int fi : dag.subgraphs[static_cast<size_t>(s)].func_indices) {
                    if (fi >= 0 && fi < static_cast<int>(dag.nodes.size())) {
                        se.func_names.push_back(dag.nodes[fi].name);
                    }
                }
            }
            se.enumerated_count = static_cast<int>(raw_count);
            se.unique_count = pstats.unique_count;
            se.feasible_count = pstats.feasible_count;
            se.selected_count = static_cast<int>(ranked.size());
            se.soft_fallback_used = pstats.soft_fallback_used;
            se.reject_histogram = std::move(pstats.reject_histogram);
            se.selected_archetypes = std::move(pstats.selected_archetypes);
        }

        aslog(1) << "ProfileGuided [Phase 2]: subgraph " << s << "/" << num_subgraphs
                 << " pruned " << raw_count << " -> " << ranked.size() << " candidates.\n";
        pools[static_cast<size_t>(s)] = std::move(ranked);
    }

    return pools;
}

// Formats the single-line `// PGAS Summary: ...` header comment emitted into generated C++ schedules.
std::string format_summary_comment(double best_wall_ns,
                                   double baseline_wall_ns,
                                   int num_subgraphs,
                                   int total_evals,
                                   const EquivalenceResult &eq) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3);
    oss << "// PGAS Summary: ";
    if (std::isfinite(best_wall_ns) && best_wall_ns > 0.0) {
        oss << "wall_time=" << (best_wall_ns * 1e-6) << " ms";
        if (std::isfinite(baseline_wall_ns) && baseline_wall_ns > 0.0) {
            oss << std::setprecision(2)
                << " (speedup vs baseline: " << (baseline_wall_ns / best_wall_ns) << "x)";
        }
    } else {
        oss << "mode=budget_fallback";
    }
    oss << ", subgraphs=" << num_subgraphs
        << ", candidates_evaluated=" << total_evals
        << ", verified=" << (eq.equivalent ? "true" : "false");
    return oss.str();
}

}  // namespace

// -----------------------------------------------------------------------------
// Public API Implementation
// -----------------------------------------------------------------------------

ScheduleTree run_tournament_and_refinement(const Pipeline &pipeline,
                                           const FuncGraphInfo &dag,
                                           const TraceReport &trace,
                                           const Target &target,
                                           const HardwareProfile &hw,
                                           const Options &options,
                                           BudgetTimer &timer,
                                           std::string *summary_comment_out,
                                           const ScheduleTree *lifted_schedule,
                                           int num_lifted_touched,
                                           int num_nontrivial_funcs,
                                           DecisionLog *decision_log) {
    DecisionLog fallback_log;
    if (decision_log == nullptr) {
        decision_log = &fallback_log;
    }
    const ScheduleMode eff_mode = resolve_effective_schedule_mode(
        options, dag, lifted_schedule, num_lifted_touched, num_nontrivial_funcs);
    {
        const char *m_str = "full";
        switch (eff_mode) {
        case ScheduleMode::Auto:
        case ScheduleMode::Full:
            m_str = "full";
            break;
        case ScheduleMode::Partial:
            m_str = "partial";
            break;
        case ScheduleMode::Refine:
            m_str = "refine";
            break;
        case ScheduleMode::Retarget:
            m_str = "retarget";
            break;
        }
        decision_log->schedule_mode = m_str;
    }

    SurrogateModel surrogate(hw);
    int total_evals = 0;
    const double t_seed0 = timer.elapsed_sec();
    PreparedSeedState seed_state = prepare_lifted_seed_and_freeze_cold_stages(
        pipeline, dag, trace, target, hw, options, eff_mode,
        lifted_schedule, num_lifted_touched, timer, surrogate, total_evals);
    if (eff_mode != ScheduleMode::Full) {
        decision_log->record_phase("phase1_seed_prep", timer.elapsed_sec() - t_seed0, timer);
    }

    if (dag.nodes.empty()) {
        decision_log->outcome_mode = "empty_pipeline";
        if (summary_comment_out != nullptr) {
            *summary_comment_out = "// PGAS Summary: empty pipeline";
        }
        return seed_state.baseline;
    }

    const ScheduleTree *seed_ptr =
        seed_state.working_seed.has_value() ? &(*seed_state.working_seed) : nullptr;
    const std::vector<Subgraph> subgraphs = build_effective_subgraphs(dag);
    const int num_subgraphs = static_cast<int>(subgraphs.size());

    // Phase 2: Candidate pool enumeration & analytical pruning.
    const double t_p2 = timer.elapsed_sec();
    std::vector<std::vector<ScheduleTree>> subgraph_pools = build_subgraph_candidate_pools(
        dag, trace, target, hw, options, seed_state.baseline, num_subgraphs, seed_ptr, decision_log);
    decision_log->record_phase("phase2_grammar_and_prune", timer.elapsed_sec() - t_p2, timer);

    if (!can_execute_target_locally(target) && options.exec_hook.empty()) {
        std::vector<ScheduleTree> rank0_per_sg(static_cast<size_t>(num_subgraphs));
        for (int s = 0; s < num_subgraphs; ++s) {
            rank0_per_sg[static_cast<size_t>(s)] = subgraph_pools[static_cast<size_t>(s)][0];
        }
        ScheduleTree roofline_winner = graft_or_single(dag, rank0_per_sg);
        const double est_ms = estimate_total_roofline_ns(roofline_winner) * 1e-6;
        decision_log->outcome_mode = "analytical_roofline";
        decision_log->equivalence_verified = true;
        decision_log->equivalence_note = "cross_target_analytical";

        aslog(1) << "ProfileGuided [Phase 2]: cross-target without exec_hook; "
                 << "emitting analytical Roofline schedule (est_roofline=" << est_ms << " ms).\n";
        if (summary_comment_out != nullptr) {
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(3)
                << "// PGAS Summary: mode=analytical_roofline (cross-target), est_roofline="
                << est_ms << " ms, subgraphs=" << num_subgraphs << ", candidates_evaluated=0";
            *summary_comment_out = oss.str();
        }
        return roofline_winner;
    }

    // Phases 3-5: Execute modular `SearchPipeline` (`SubgraphGroupScreen` -> `TacticalGroupMerge`
    // -> `BottleneckCEGAR` -> `GuardAndConfirm`).
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, options.tuning);
    const bool has_refined_seed_time =
        (eff_mode == ScheduleMode::Refine && std::isfinite(seed_state.seed_wall_ns));

    SearchSession session{pipeline,
                          dag,
                          &trace,
                          target,
                          hw_model,
                          options,
                          timer,
                          seed_state.baseline,
                          has_refined_seed_time ?
                              seed_state.seed_wall_ns :
                              std::numeric_limits<double>::infinity(),
                          total_evals,
                          seed_state.seed_metrics,
                          decision_log};
    session.baseline_tree = seed_state.baseline;
    session.baseline_wall_ns = seed_state.seed_wall_ns;
    session.seed_ptr = seed_ptr;
    session.eff_mode = eff_mode;
    session.subgraphs = subgraphs;
    session.subgraph_pools = std::move(subgraph_pools);
    session.surrogate = &surrogate;
    if (has_refined_seed_time) {
        session.timed_candidates.push_back(
            TimedCandidate{seed_state.baseline, seed_state.seed_wall_ns});
        session.evaluated_hashes.insert(seed_state.baseline.structural_hash());
    }

    SearchPipeline search_pipeline;
    search_pipeline.add_stage(make_subgraph_group_screen_stage());
    search_pipeline.add_stage(make_tactical_group_merge_stage());
    search_pipeline.add_stage(make_bottleneck_cegar_stage());
    search_pipeline.add_stage(make_guard_and_confirm_stage());
    search_pipeline.execute(session);

    if (summary_comment_out != nullptr) {
        *summary_comment_out = format_summary_comment(
            session.best_score_ns, session.baseline_wall_ns, num_subgraphs,
            session.total_evaluations, session.equivalence_result);
    }

    return session.best_tree;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
