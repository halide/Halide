#ifndef HALIDE_PROFILE_GUIDED_SEARCH_PIPELINE_H
#define HALIDE_PROFILE_GUIDED_SEARCH_PIPELINE_H

// The measured search stages run by `run_search` (SearchDriver.h), in order:
//   1. screen_subgraph_groups  - whole-pipeline screening of Phase 2 candidates (compact DAGs)
//                                or isolated per-subgraph screening + grafted seeds (large DAGs),
//   2. merge_tactical_groups   - `TacticRegistry` group merges ranked by `MemoizedGroupEvaluator`,
//                                then per-Func profile counters for the best schedule,
//   3. run_bottleneck_cegar    - bottleneck-directed coordinate descent ranked by `SurrogateModel`,
//   4. guard_and_confirm       - `.specialize()` guard confirmation and Phase 5 equivalence check.

#include "Analyzer.h"
#include "DecisionLog.h"
#include "EquivalenceVerifier.h"
#include "GroupEval.h"
#include "HardwareModel.h"
#include "Options.h"
#include "ScheduleState.h"
#include "SurrogateModel.h"

#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Structural hash of fusion `group` in `tree`, computed without lowering: mixes the member Func
// schedules, the group's sink intermediate sizes, and any external producer virtual nodes
// (`WrapEdge` / `SplitCone`, ...) that target the group. Equal hashes time the same.
uint64_t compute_fusion_group_hash(const FuncGraphInfo &dag,
                                   const ScheduleTree &tree,
                                   const Subgraph &group);

struct CostEvaluation {
    bool succeeded = false;
    double estimated_ns = 0.0;
};

// Estimates whole-pipeline candidate times from cached per-fusion-group timings, keyed by
// `compute_fusion_group_hash`, so only groups a candidate changed are compiled and timed.
class MemoizedGroupEvaluator {
public:
    MemoizedGroupEvaluator(const Pipeline &pipeline,
                           const FuncGraphInfo &dag,
                           const Target &target,
                           const HardwareModel &hw_model,
                           const Options &options);

    // Returns one estimate per candidate: the sum of its groups' isolated times plus intermediate
    // allocation cost (and launch cost per extra group on GPU), timing only uncached groups.
    // Single-group candidates and candidates with a group that cannot be isolated are timed as
    // whole pipelines instead. Stops once `timer` has less than `reserve_sec` (+0.25 s) left.
    std::vector<CostEvaluation> evaluate_batch(const std::vector<ScheduleTree> &candidates,
                                               BudgetTimer &timer,
                                               double reserve_sec,
                                               int &total_evals);

    int cache_hits() const {
        return cache_hits_;
    }
    int cache_misses() const {
        return cache_misses_;
    }
    size_t cache_size() const {
        return cache_.size();
    }

private:
    struct CachedGroupEntry {
        bool succeeded = false;
        double wall_ns = 0.0;
        int64_t intermediate_bytes = 0;
    };

    const Pipeline &pipeline_;
    const FuncGraphInfo &dag_;
    const Target &target_;
    const HardwareModel &hw_model_;
    Options group_options_;
    std::unordered_map<uint64_t, CachedGroupEntry> cache_;
    int cache_hits_ = 0;
    int cache_misses_ = 0;
};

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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_PIPELINE_H
