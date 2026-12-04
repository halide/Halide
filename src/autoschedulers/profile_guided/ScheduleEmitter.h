#ifndef HALIDE_PGAS_SCHEDULE_EMITTER_H
#define HALIDE_PGAS_SCHEDULE_EMITTER_H

#include "DAGAnalyzer.h"
#include "ScheduleTree.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

// Emits the C++ body statements for Module::emit_schedule_file() (matching the
// `pipeline` and `target` parameters in `apply_schedule_<name>`).
std::string emit_schedule_source(const ScheduleTree &tree,
                                 const DAGInfo &dag,
                                 const Target &target,
                                 const std::string &summary_comment = "");

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PGAS_SCHEDULE_EMITTER_H
