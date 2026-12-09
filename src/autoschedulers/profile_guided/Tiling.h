#ifndef HALIDE_PROFILE_GUIDED_TILING_H
#define HALIDE_PROFILE_GUIDED_TILING_H

#include "Helpers.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Schedules every stage of `node`: canonical tiling of the pure Stage 0 (Rule 2: CPU cache-line
// SIMD, 1D strips, 2D L2 tiles, workload-aware channel ordering, and GPU block/thread/coarsening)
// followed by update-stage RDom decomposition (Rule 3, see `Reduction.h`). `compute_box_extents`
// optionally supplies the exact `Internal::box_required` extents of `node` per invocation at its
// enclosing `compute_at` site.
void apply_stage_schedules(FuncScheduleSpec &spec,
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

#endif  // HALIDE_PROFILE_GUIDED_TILING_H
