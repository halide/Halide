#ifndef HALIDE_PROFILE_GUIDED_PLACEMENT_H
#define HALIDE_PROFILE_GUIDED_PLACEMENT_H

#include "Analyzer.h"
#include "CandidateConfig.h"
#include "HardwareProfile.h"
#include "ProxyTrace.h"
#include "ScheduleTree.h"
#include "TuningConfig.h"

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
                                 const GrammarTuningConfig &gtune = GrammarTuningConfig{});

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PLACEMENT_H
