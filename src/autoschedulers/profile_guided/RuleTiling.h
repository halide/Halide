#ifndef HALIDE_PROFILE_GUIDED_RULE_TILING_H
#define HALIDE_PROFILE_GUIDED_RULE_TILING_H

#include "RuleHelpers.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Rule 2: Canonical Tiling Grammar for pure stages (CPU cache-line SIMD, 1D strips,
// 2D L2 tiles, workload-aware channel ordering, and GPU block/thread/coarsening).
// `compute_box_extents` optionally supplies the exact `Internal::box_required` extents
// of `node` per invocation at its enclosing `compute_at` site.
void apply_rule2_canonical_tiling(FuncScheduleSpec &spec,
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

#endif  // HALIDE_PROFILE_GUIDED_RULE_TILING_H
