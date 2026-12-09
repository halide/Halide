#ifndef HALIDE_PROFILE_GUIDED_CANDIDATES_H
#define HALIDE_PROFILE_GUIDED_CANDIDATES_H

#include "Analyzer.h"
#include "HardwareProfile.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"
#include "TuningConfig.h"

#include <cstdint>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Builds a safe, hardware-vectorized/parallelized compute_root baseline schedule
// for the entire pipeline (preserving any locked entries in `locked_seed` when provided).
ScheduleTree generate_baseline_schedule(const FuncGraphInfo &dag,
                                        const Target &target,
                                        const HardwareProfile &hw,
                                        const TuningConfig &tuning = TuningConfig{},
                                        const ScheduleTree *locked_seed = nullptr);

// Enumerates deduplicated candidate ScheduleTrees for a single subgraph using the
// Algebraic Spanning Grammar, respecting any `ScheduleLock` masks on `locked_seed`.
std::vector<ScheduleTree> enumerate_subgraph_candidates(const FuncGraphInfo &dag,
                                                        const TraceReport &trace,
                                                        int subgraph_id,
                                                        const Target &target,
                                                        const HardwareProfile &hw,
                                                        int max_candidates,
                                                        uint64_t seed,
                                                        const TuningConfig &tuning = TuningConfig{},
                                                        const ScheduleTree *locked_seed = nullptr,
                                                        const ScheduleTree *precomputed_baseline = nullptr);

// Grafts one ScheduleTree per subgraph into a single composite pipeline ScheduleTree.
ScheduleTree graft_subgraph_schedules(const FuncGraphInfo &dag,
                                      const std::vector<ScheduleTree> &per_subgraph_trees);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_CANDIDATES_H
