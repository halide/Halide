#ifndef HALIDE_PROFILE_GUIDED_SEARCH_PIPELINE_H
#define HALIDE_PROFILE_GUIDED_SEARCH_PIPELINE_H

// Pre-lowering `ScheduleTree`-hash `MemoizedGroupEvaluator` and composable `SearchStage` /
// `SearchPipeline` interfaces (Layer 4).

#include "Analyzer.h"
#include "DecisionLog.h"
#include "EquivalenceVerifier.h"
#include "GroupEval.h"
#include "HardwareModel.h"
#include "Options.h"
#include "ScheduleState.h"
#include "SurrogateModel.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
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

// Composable SearchSession & SearchStage pipeline for custom search orchestration.
struct SearchSession {
    const Pipeline &pipeline;
    const FuncGraphInfo &dag;
    const TraceReport *trace = nullptr;
    const Target &target;
    const HardwareModel &hw_model;
    const Options &options;
    BudgetTimer &timer;
    ScheduleTree best_tree;
    double best_score_ns = 0.0;
    int total_evaluations = 0;
    std::map<std::string, FuncProfileMetrics> best_metrics;
    DecisionLog *decision_log = nullptr;

    // Optional multi-stage empirical search state populated by `TournamentSearch`:
    ScheduleTree baseline_tree;
    double baseline_wall_ns = std::numeric_limits<double>::infinity();
    const ScheduleTree *seed_ptr = nullptr;
    ScheduleMode eff_mode = ScheduleMode::Full;
    std::vector<Subgraph> subgraphs;
    std::vector<std::vector<ScheduleTree>> subgraph_pools;
    SurrogateModel *surrogate = nullptr;
    std::vector<TimedCandidate> timed_candidates;
    std::set<uint64_t> evaluated_hashes;
    EquivalenceResult equivalence_result;
};

class SearchStage {
public:
    virtual ~SearchStage() = default;
    virtual std::string_view name() const = 0;
    virtual void run(SearchSession &session) = 0;
};

class SearchPipeline {
public:
    void add_stage(std::unique_ptr<SearchStage> stage);
    void execute(SearchSession &session) const;

private:
    std::vector<std::unique_ptr<SearchStage>> stages_;
};

// Production empirical SearchStages:
std::unique_ptr<SearchStage> make_subgraph_group_screen_stage();
std::unique_ptr<SearchStage> make_tactical_group_merge_stage();
std::unique_ptr<SearchStage> make_bottleneck_cegar_stage();
std::unique_ptr<SearchStage> make_guard_and_confirm_stage();

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_PIPELINE_H
