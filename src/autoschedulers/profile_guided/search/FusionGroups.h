#ifndef HALIDE_PROFILE_GUIDED_SEARCH_FUSION_GROUPS_H
#define HALIDE_PROFILE_GUIDED_SEARCH_FUSION_GROUPS_H

// Fusion-group partitioning, isolated per-group profile metrics, and memoized group-level
// candidate evaluation (`GroupEvaluator`).

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "runner/Runner.h"
#include "schedule/Schedule.h"
#include "search/Diagnostics.h"
#include "search/Surrogate.h"

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Partitions `tree` into fusion groups. A group is one Func realized at root (its sink) plus every
// Func computed inside the sink's loop nest; inlined Funcs join each group that reads them.
// `external_producer_indices` are the other groups' sinks the group reads (through inlined Funcs
// too), which `try_build_isolated_subpipeline` replaces with input buffers.
std::vector<Subgraph> partition_into_groups(const FuncGraphInfo &dag, const ScheduleTree &tree);

// `group_sinks` entry of a Func inlined into its readers' groups.
constexpr int kInlinedIntoGroups = -1;

// Index of the group sink each Func is realized under (the root-realized Func whose loop nest
// computes it), or `kInlinedIntoGroups`.
std::vector<int> group_sinks(const FuncGraphInfo &dag, const ScheduleTree &tree);

// Measures isolated per-group runtimes (plus intermediate allocation and GPU launch overhead)
// for `tree` when sampling `Target::Profile` counters are unavailable (GPU, SME2, or >=22-node
// CPU graphs), attributing each group's measured time onto `out_metrics` and optional `dlog`.
bool measure_group_profile_metrics(const Pipeline &pipeline,
                                   const FuncGraphInfo &dag,
                                   const ScheduleTree &tree,
                                   const Target &target,
                                   const HardwareProfile &hw,
                                   const Options &options,
                                   BudgetTimer &timer,
                                   double reserve_sec,
                                   int &total_evals,
                                   std::map<std::string, FuncProfileMetrics> &out_metrics,
                                   DecisionLog *dlog = nullptr);

// Bytes allocated per call for group sink `sink_index` when it is an intermediate (0 for outputs):
// the region the schedule computes, including RoundUp tails.
int64_t intermediate_sink_bytes(const FuncGraphInfo &dag, const ScheduleTree &tree, int sink_index);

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
class GroupEvaluator {
public:
    GroupEvaluator(const Pipeline &pipeline,
                   const FuncGraphInfo &dag,
                   const Target &target,
                   const HardwareModel &hw_model,
                   const Options &options,
                   SurrogateModel *surrogate = nullptr,
                   const TraceReport *trace = nullptr);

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
    SurrogateModel *surrogate_ = nullptr;
    const TraceReport *trace_ = nullptr;
    std::unordered_map<uint64_t, CachedGroupEntry> cache_;
    int cache_hits_ = 0;
    int cache_misses_ = 0;
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_FUSION_GROUPS_H
