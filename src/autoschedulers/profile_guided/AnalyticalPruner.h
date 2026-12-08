#ifndef HALIDE_PROFILE_GUIDED_ANALYTICAL_PRUNER_H
#define HALIDE_PROFILE_GUIDED_ANALYTICAL_PRUNER_H

#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"
#include "TuningConfig.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct PruneDecision {
    bool feasible = true;
    bool repaired_tlb = false;
    double roofline_lower_bound_ns = 0.0;
    std::string reject_reason;
};

struct SubgraphPruneStats {
    int unique_count = 0;
    int feasible_count = 0;
    bool soft_fallback_used = false;
    std::map<std::string, int> reject_histogram;
    std::vector<std::string> selected_archetypes;
};

// Evaluates the 5 physical pruning equations on `candidate` for `subgraph_id`,
// annotating estimated L1/L2/TLB/Roofline fields on each FuncScheduleSpec and
// optionally injecting strip/channel splits when TLB active pages exceed budget.
PruneDecision evaluate_and_prune_subgraph(ScheduleTree &candidate,
                                          const DAGInfo &dag,
                                          const TraceReport &trace,
                                          int subgraph_id,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          uint64_t memory_limit_bytes = 0,
                                          const TuningConfig &tuning = TuningConfig{});

// Prunes infeasible schedules, deduplicates by structural hash, sorts by Roofline
// lower-bound latency, and retains up to `keep_top_k` diverse candidates (always
// preserving at least one valid schedule via baseline fallback).
std::vector<ScheduleTree> filter_and_rank_candidates(std::vector<ScheduleTree> candidates,
                                                     const DAGInfo &dag,
                                                     const TraceReport &trace,
                                                     int subgraph_id,
                                                     const Target &target,
                                                     const HardwareProfile &hw,
                                                     int keep_top_k,
                                                     uint64_t memory_limit_bytes = 0,
                                                     const TuningConfig &tuning = TuningConfig{},
                                                     SubgraphPruneStats *stats_out = nullptr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ANALYTICAL_PRUNER_H
