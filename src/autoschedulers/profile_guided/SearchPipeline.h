#ifndef HALIDE_PROFILE_GUIDED_SEARCH_PIPELINE_H
#define HALIDE_PROFILE_GUIDED_SEARCH_PIPELINE_H

// Pluggable `CostEvaluator` (including pre-lowering `ScheduleTree`-hash `MemoizedGroupEvaluator`)
// and composable `SearchStage` / `SearchPipeline` interfaces (Layer 4).

#include "Analyzer.h"
#include "DecisionLog.h"
#include "GroupEval.h"
#include "HardwareModel.h"
#include "Options.h"
#include "ScheduleState.h"
#include "SurrogateModel.h"
#include "Tactics.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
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
    bool exact_wall_clock = false;
};

class CostEvaluator {
public:
    virtual ~CostEvaluator() = default;
    virtual std::string_view name() const = 0;
    virtual CostEvaluation evaluate(const ScheduleTree &candidate, double budget_sec) = 0;
};

// 1. Fast `<0.1 ms` static Roofline + capacity evaluator (`ScheduleState`).
class AnalyticalCostEvaluator final : public CostEvaluator {
public:
    AnalyticalCostEvaluator(const FuncGraphInfo &dag,
                            const TraceReport *trace,
                            const HardwareModel &hw_model);
    std::string_view name() const override {
        return "AnalyticalCost";
    }
    CostEvaluation evaluate(const ScheduleTree &candidate, double budget_sec) override;

private:
    const FuncGraphInfo &dag_;
    const TraceReport *trace_ = nullptr;
    const HardwareModel &hw_model_;
};

// 2. Fast `<0.2 ms` online regularized `SurrogateModel` evaluator.
class SurrogateCostEvaluator final : public CostEvaluator {
public:
    SurrogateCostEvaluator(const FuncGraphInfo &dag,
                           const HardwareProfile &hw,
                           const SurrogateModel &surrogate);
    std::string_view name() const override {
        return "SurrogateCost";
    }
    CostEvaluation evaluate(const ScheduleTree &candidate, double budget_sec) override;

private:
    const FuncGraphInfo &dag_;
    const HardwareProfile &hw_;
    const SurrogateModel &surrogate_;
};

// 3. Pre-lowering `ScheduleTree`-hash `MemoizedGroupEvaluator`: compiles and benchmarks ONLY
//    uncached/mutated fusion groups while reusing unchanged groups in O(1) (`0 ms`).
class MemoizedGroupEvaluator final : public CostEvaluator {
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

    std::string_view name() const override {
        return "MemoizedGroup";
    }

    CostEvaluation evaluate(const ScheduleTree &candidate, double budget_sec) override;

    // Evaluates a batch of candidates, deduplicating shared uncached groups across the entire
    // batch and returning one `CostEvaluation` per candidate.
    std::vector<CostEvaluation> evaluate_batch(const std::vector<ScheduleTree> &candidates,
                                               BudgetTimer &timer,
                                               double reserve_sec,
                                               int &total_evals,
                                               DecisionLog *dlog = nullptr);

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
    size_t num_stages() const {
        return stages_.size();
    }

private:
    std::vector<std::unique_ptr<SearchStage>> stages_;
};

// Built-in reusable SearchStages:
std::unique_ptr<SearchStage> make_analytical_seed_stage(const ScheduleTree *locked_seed = nullptr);
std::unique_ptr<SearchStage> make_tactical_group_beam_stage(
    const TacticRegistry *registry = nullptr,
    int max_rounds = 2,
    int max_moves_per_round = 10);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_PIPELINE_H
