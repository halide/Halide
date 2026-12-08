#ifndef HALIDE_PGAS_RULE_GENERATOR_H
#define HALIDE_PGAS_RULE_GENERATOR_H

#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "PGASTuningConfig.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"

#include <cstdint>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

// Builds a safe, hardware-vectorized/parallelized compute_root baseline schedule
// for the entire pipeline (preserving any locked entries in `locked_seed` when provided).
ScheduleTree generate_baseline_schedule(const DAGInfo &dag,
                                        const Target &target,
                                        const HardwareProfile &hw,
                                        const PGASTuningConfig &tuning = PGASTuningConfig{},
                                        const ScheduleTree *locked_seed = nullptr);

// Enumerates deduplicated candidate ScheduleTrees for a single subgraph using the
// Algebraic Spanning Grammar, respecting any `ScheduleLock` masks on `locked_seed`.
std::vector<ScheduleTree> enumerate_subgraph_candidates(const DAGInfo &dag,
                                                        const TraceReport &trace,
                                                        int subgraph_id,
                                                        const Target &target,
                                                        const HardwareProfile &hw,
                                                        int max_candidates,
                                                        uint64_t seed,
                                                        const PGASTuningConfig &tuning = PGASTuningConfig{},
                                                        const ScheduleTree *locked_seed = nullptr,
                                                        const ScheduleTree *precomputed_baseline = nullptr);

// Grafts one ScheduleTree per subgraph into a single composite pipeline ScheduleTree.
ScheduleTree graft_subgraph_schedules(const DAGInfo &dag,
                                      const std::vector<ScheduleTree> &per_subgraph_trees);

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PGAS_RULE_GENERATOR_H
