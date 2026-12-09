#ifndef HALIDE_PROFILE_GUIDED_REDUCTION_H
#define HALIDE_PROFILE_GUIDED_REDUCTION_H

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

// Rule 3: Reduction (RDom) & Update Stage Decomposition (pure updates, sequential
// recurrences, histogram/scatter rfactor & atomic schedules, 2D/3D register-blocked
// accumulators, and RVar outer staging scopes). Called by `apply_stage_schedules` after
// Stage 0 tiling.
void apply_rdom_decomposition(FuncScheduleSpec &spec,
                              const FuncNode &node,
                              const TraceReport *trace,
                              const Target &target,
                              const HardwareProfile &hw,
                              const CPUCandidateConfig &cpu_cfg,
                              const GPUCandidateConfig &gpu_cfg,
                              const GrammarTuningConfig &gtune = GrammarTuningConfig{},
                              const std::vector<int64_t> *compute_box_extents = nullptr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_REDUCTION_H
