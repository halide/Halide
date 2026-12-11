#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATES_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATES_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATES_H
