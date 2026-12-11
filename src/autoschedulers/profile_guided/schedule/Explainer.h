#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_EXPLAINER_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_EXPLAINER_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"
#include "search/Diagnostics.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Fills `FuncScheduleSpec::reason` for every Func in `tree` with a short plain-language
// explanation of its directives, derived from the final schedule itself: buffer sizes against
// the cache hierarchy, where each Func is computed and stored, task counts against hardware
// threads, vector widths against native widths, and (when `log` is given) measured runtime
// shares. Decisions that look questionable on these same facts get a "Check:" note.
void explain_schedule(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      const Target &target,
                      const HardwareProfile &hw,
                      const DecisionLog *log = nullptr,
                      const TuningConfig &tuning = TuningConfig{});

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_EXPLAINER_H
