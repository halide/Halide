#ifndef HALIDE_PGAS_RULE_PLACEMENT_H
#define HALIDE_PGAS_RULE_PLACEMENT_H

#include "RuleHelpers.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

// Rule 1: Placement & Storage Lattice (reverse-topological subgraph walk choosing
// ComputeInline, StoreAtComputeAt, ComputeAt, or ComputeRoot with Stack/GPUShared,
// hoist_storage, fold_storage, align_storage, and gather storage reordering).
void apply_rule1_placement_and_storage(ScheduleTree &tree,
                                       const DAGInfo &dag,
                                       const TraceReport *trace,
                                       const Subgraph &sg,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       const CPUCandidateConfig &cpu_cfg,
                                       const GPUCandidateConfig &gpu_cfg,
                                       const GrammarTuningConfig &gtune = GrammarTuningConfig{});

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PGAS_RULE_PLACEMENT_H
