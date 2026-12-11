#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_PLACEMENT_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_PLACEMENT_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"
#include "synthesis/CandidateConfig.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Rule 1: Placement & Storage Lattice (reverse-topological subgraph walk choosing
// ComputeInline, StoreAtComputeAt, ComputeAt, or ComputeRoot with Stack/GPUShared,
// hoist_storage, fold_storage, align_storage, and gather storage reordering).
void apply_placement_and_storage(ScheduleTree &tree,
                                 const FuncGraphInfo &dag,
                                 const TraceReport *trace,
                                 const Subgraph &sg,
                                 const Target &target,
                                 const HardwareProfile &hw,
                                 const CPUCandidateConfig &cpu_cfg,
                                 const GPUCandidateConfig &gpu_cfg,
                                 const GrammarConfig &gtune = GrammarConfig{});

// Grafts one ScheduleTree per subgraph into a single composite pipeline ScheduleTree.
ScheduleTree graft_subgraph_schedules(const FuncGraphInfo &dag,
                                      const std::vector<ScheduleTree> &per_subgraph_trees);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_PLACEMENT_H
