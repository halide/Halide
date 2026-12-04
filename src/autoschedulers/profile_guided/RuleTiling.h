#ifndef HALIDE_PGAS_RULE_TILING_H
#define HALIDE_PGAS_RULE_TILING_H

#include "RuleHelpers.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

// Rule 2: Canonical Tiling Grammar for pure stages (CPU cache-line SIMD, 1D strips,
// 2D L2 tiles, workload-aware channel ordering, and GPU block/thread/coarsening).
void apply_rule2_canonical_tiling(FuncScheduleSpec &spec,
                                  const FuncNode &node,
                                  const TraceReport *trace,
                                  const Target &target,
                                  const HardwareProfile &hw,
                                  const CPUCandidateConfig &cpu_cfg,
                                  const GPUCandidateConfig &gpu_cfg,
                                  const GrammarTuningConfig &gtune = GrammarTuningConfig{});

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PGAS_RULE_TILING_H
