#ifndef HALIDE_PROFILE_GUIDED_SEARCH_SEARCH_H
#define HALIDE_PROFILE_GUIDED_SEARCH_SEARCH_H

// Measured search orchestration: `run_search` driver, isomorphic-subgraph transfer,
// grafting helpers, and the four search stages (screen -> merge -> CEGAR -> guard/confirm).

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "runner/Runner.h"
#include "schedule/Schedule.h"
#include "schedule/State.h"
#include "search/Diagnostics.h"
#include "search/Groups.h"
#include "search/Surrogate.h"
#include "search/Verifier.h"
#include "synthesis/Candidates.h"
#include "synthesis/Placement.h"
#include "util/BudgetTimer.h"

#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Equivalence class of structurally isomorphic subgraphs sharing identical op profiles, stage
// ranks, incoming edge stencil/resampling footprints, and cache-residency tier (L1, L2, or DRAM),
// so the search times only the representative and transfers its winners to the other members.
struct SubgraphIsoGroup {
    uint64_t signature_hash = 0;
    int representative_sg = 0;
    std::vector<int> member_subgraphs;
};

// Sum of `estimated_root_points` over the Funcs of `sg`.
int64_t subgraph_root_points(const FuncGraphInfo &dag, const Subgraph &sg);

// Partitions `subgraphs` into canonical structural isomorphism classes modulo spatial extent
// (separating L1-resident, L2-resident, and DRAM-streaming working-set tiers so coarse apex
// pyramid octaves never inherit streaming DRAM schedules from full-resolution octaves).
// Pure function with no side effects.
std::vector<SubgraphIsoGroup> build_subgraph_isomorphism_groups(
    const FuncGraphInfo &dag,
    const std::vector<Subgraph> &subgraphs,
    const HardwareProfile &hw);

// Transfers the winning candidate configuration at `rep_pool[winning_rep_variant]` onto
// isomorphic peer subgraph `peer_sg` by matching normalized structural schedule traits
// (placement pattern, memory types, fold/stage flags, and relative split/unroll structure)
// within `peer_pool`. Returns the best matching variant index in `peer_pool`.
// Pure function with no side effects.
int transfer_isomorphic_winner_variant(const Subgraph &rep_sg,
                                       const ScheduleTree &rep_winner,
                                       const Subgraph &peer_sg,
                                       const std::vector<ScheduleTree> &peer_pool);

// Combines one schedule per subgraph into a whole-pipeline tree; with no subgraph partition,
// the single entry already covers the whole pipeline.
inline ScheduleTree graft_or_single(const FuncGraphInfo &dag,
                                    const std::vector<ScheduleTree> &per_sg) {
    if (per_sg.empty()) {
        return ScheduleTree{};
    }
    if (dag.subgraphs.empty()) {
        return per_sg[0];
    }
    return graft_subgraph_schedules(dag, per_sg);
}

// The analytical Roofline pick: each subgraph's Phase 2 rank-0 candidate, grafted together.
inline ScheduleTree rank0_composite(const FuncGraphInfo &dag,
                                    const std::vector<std::vector<ScheduleTree>> &subgraph_pools) {
    std::vector<ScheduleTree> per_sg;
    per_sg.reserve(subgraph_pools.size());
    for (const std::vector<ScheduleTree> &pool : subgraph_pools) {
        per_sg.push_back(pool[0]);
    }
    return graft_or_single(dag, per_sg);
}

// Adds one surrogate observation per Func with profiled time in `res`.
inline void record_surrogate_observations(SurrogateModel &surrogate,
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

struct TimedCandidate {
    ScheduleTree tree;
    double wall_time_ns = std::numeric_limits<double>::infinity();
};

// Read-only inputs shared by the search stages.
struct SearchInputs {
    const Pipeline &pipeline;
    const FuncGraphInfo &dag;
    const TraceReport *trace = nullptr;
    const Target &target;
    const HardwareModel &hw_model;
    const Options &options;
    // Fallback schedule (the lifted schedule in Refine mode, otherwise the baseline).
    const ScheduleTree &baseline_tree;
    // Locked user seed for Partial/Refine/Retarget modes, or null.
    const ScheduleTree *seed_ptr = nullptr;
    const std::vector<Subgraph> &subgraphs;
    // Phase 2 candidates per subgraph, best first; never empty.
    const std::vector<std::vector<ScheduleTree>> &subgraph_pools;
};

// Search state updated by the stages.
struct SearchState {
    BudgetTimer &timer;
    DecisionLog &log;
    SurrogateModel &surrogate;
    ScheduleTree best_tree;
    double best_score_ns = std::numeric_limits<double>::infinity();
    double baseline_wall_ns = std::numeric_limits<double>::infinity();
    int total_evaluations = 0;
    std::map<std::string, FuncProfileMetrics> best_metrics;
    // Every successfully measured whole-pipeline candidate (runner-ups for crossover and
    // equivalence fallback).
    std::vector<TimedCandidate> timed_candidates;
    // Structural hashes already measured or queued, so no candidate is timed twice.
    std::set<uint64_t> evaluated_hashes;
    EquivalenceResult equivalence_result;
};

void screen_subgraph_groups(const SearchInputs &in, SearchState &st);
void merge_tactical_groups(const SearchInputs &in, SearchState &st);
void run_bottleneck_cegar(const SearchInputs &in, SearchState &st);
void guard_and_confirm(const SearchInputs &in, SearchState &st);

// Runs the search after Phase 1 analysis and returns the winning ScheduleTree:
//   - resolves `ScheduleMode::Auto` and prepares the lifted seed (profiling it in Refine mode),
//   - Phase 2: enumerates and analytically prunes candidates per subgraph,
//   - on targets that cannot run locally (and no `exec_hook`), returns the grafted rank-0
//     Roofline candidates without measuring,
//   - otherwise runs the measured stages in SearchPipeline.h (subgraph screening, group
//     merges, bottleneck CEGAR, guard confirmation and Phase 5 equivalence verification).
// `summary_comment_out` receives the `// PGAS Summary: ...` line for the emitted schedule.
ScheduleTree run_search(const Pipeline &pipeline,
                        const FuncGraphInfo &dag,
                        const TraceReport &trace,
                        const Target &target,
                        const HardwareProfile &hw,
                        const Options &options,
                        BudgetTimer &timer,
                        std::string *summary_comment_out = nullptr,
                        const ScheduleTree *lifted_schedule = nullptr,
                        int num_lifted_touched = 0,
                        int num_nontrivial_funcs = 0,
                        DecisionLog *decision_log = nullptr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_SEARCH_H
