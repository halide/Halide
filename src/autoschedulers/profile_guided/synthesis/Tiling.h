#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_TILING_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_TILING_H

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
                           const GrammarConfig &gtune = GrammarConfig{},
                           const std::vector<int64_t> *compute_box_extents = nullptr);

// Tail strategy for splitting a loop by `factor`: `ShiftInwards` for a pure CPU stage whose safe
// extent holds at least two full blocks (and not a parallel outer loop under a sanitizer),
// otherwise `GuardWithIf`.
TailStrategy select_tail_strategy(int stage_index,
                                  bool is_rvar,
                                  int64_t safe_extent,
                                  int factor,
                                  const Target &target,
                                  bool outer_is_parallel);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_TILING_H
