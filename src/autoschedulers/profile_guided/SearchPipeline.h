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

// Computes a deterministic `<0.05 ms` structural hash of fusion `group` directly on `tree`
// without invoking `libHalide` `lower()`: mixes member Func ScheduleSpecs, sink RoundUp bounds,
// and any external producer `WrapEdge` / `SplitCone` virtual nodes targeting `group`.
uint64_t compute_fusion_group_hash(const FuncGraphInfo &dag,
                                   const ScheduleTree &tree,
                                   const Subgraph &group);

struct CostEvaluation {
    bool succeeded = false;
    double estimated_ns = 0.0;
};

// Pre-lowering `ScheduleTree`-hash `MemoizedGroupEvaluator`: compiles and benchmarks ONLY
// uncached/mutated fusion groups while reusing unchanged groups in O(1) (`0 ms`).
class MemoizedGroupEvaluator {
public:
    struct CachedGroupEntry {
        bool succeeded = false;
        double wall_ns = 0.0;
        double compile_sec = 0.0;
        int64_t intermediate_bytes = 0;
    };

    MemoizedGroupEvaluator(const Pipeline &pipeline,
                           const FuncGraphInfo &dag,
                           const Target &target,
                           const HardwareModel &hw_model,
                           const Options &options);

    // Evaluates a batch of candidates, deduplicating shared uncached groups across the entire
    // batch and returning one `CostEvaluation` per candidate.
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
