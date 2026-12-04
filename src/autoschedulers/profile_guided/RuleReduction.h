#ifndef HALIDE_PGAS_RULE_REDUCTION_H
#define HALIDE_PGAS_RULE_REDUCTION_H

#include "RuleHelpers.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

// Rule 3: Reduction (RDom) & Update Stage Decomposition (pure updates, sequential
// recurrences, histogram/scatter rfactor & atomic schedules, and SIMD accumulators).
void apply_rule3_rdom_decomposition(FuncScheduleSpec &spec,
                                    const FuncNode &node,
                                    const TraceReport *trace,
                                    const Target &target,
                                    const HardwareProfile &hw,
                                    const CPUCandidateConfig &cpu_cfg,
                                    const GPUCandidateConfig &gpu_cfg);

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PGAS_RULE_REDUCTION_H
