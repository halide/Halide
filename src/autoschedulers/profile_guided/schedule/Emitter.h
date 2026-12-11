#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_EMITTER_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_EMITTER_H

#include "analysis/Analyzer.h"
#include "schedule/Schedule.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Emits the C++ body statements for Module::emit_schedule_file() (matching the
// `pipeline` and `target` parameters in `apply_schedule_<name>`).
std::string emit_schedule_source(const ScheduleTree &tree,
                                 const FuncGraphInfo &dag,
                                 const Target &target,
                                 const std::string &summary_comment = "");

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_EMITTER_H
