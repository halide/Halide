#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_EMITTER_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_EMITTER_H

#include "analysis/Analyzer.h"
#include "schedule/Schedule.h"

#include <functional>
#include <iosfwd>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Emits the C++ body statements for Module::emit_schedule_file() (matching the
// `pipeline` and `target` parameters in `apply_schedule_<name>`) by formatting the structured
// `ScheduleExecutionLog` recorded by `ScheduleTree::apply_to_pipeline`. When `exec_log` is null,
// deep-copies a scratch `Pipeline` from `dag` and lowers `tree` onto it to capture the log.
std::string emit_schedule_source(const ScheduleTree &tree,
                                 const FuncGraphInfo &dag,
                                 const Target &target,
                                 const std::string &summary_comment = "",
                                 const ScheduleExecutionLog *exec_log = nullptr);

// Maps `(anchor Func name, anchor loop var)` to the loop where emitted wrapper storage is hoisted.
using HoistVarResolver = std::function<std::string(const std::string &, const std::string &)>;

// Emits standalone C++ `.schedule.h` statements for Pass 0 `SplitCone` declarations on `spec`.
std::vector<std::string> emit_clone_decls_cpp(
    const FuncScheduleSpec &spec,
    const std::string &fc,
    bool is_extern,
    const std::map<std::string, size_t> &name_to_pos,
    const std::vector<std::string> &func_cnames,
    std::set<std::string> &used_identifiers,
    std::ostringstream &body_out);

// Emits standalone C++ `.schedule.h` statements for the `SelfWrapRoot`, `WrapEdge`, and `SplitCone`
// staging specs on `spec`.
void emit_staging_cpp(
    const FuncScheduleSpec &spec,
    const std::string &fc,
    bool is_extern,
    const std::vector<std::string> &clone_cnames,
    const std::map<std::string, size_t> &name_to_pos,
    const std::vector<std::string> &func_cnames,
    const Target &target,
    std::ostringstream &body_out,
    const HoistVarResolver &resolve_hoist_var = {});

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_EMITTER_H
