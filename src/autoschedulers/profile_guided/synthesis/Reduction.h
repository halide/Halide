#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_REDUCTION_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_REDUCTION_H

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
                              const GrammarConfig &gtune = GrammarConfig{},
                              const std::vector<int64_t> *compute_box_extents = nullptr);

// Parallelism-deficit .rfactor() split synthesis from RVar divisors & missing parallel work.
std::vector<int> synthesize_rfactor_splits(int64_t rvar_extent,
                                           int64_t pure_parallelism,
                                           int64_t target_parallelism,
                                           int natural_v);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_REDUCTION_H
