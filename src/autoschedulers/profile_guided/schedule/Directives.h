#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_DIRECTIVES_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_DIRECTIVES_H

// Central registry for backend-specific `TargetDirective` handlers. Each directive registers its
// legality checks, Halide lowering (including `ScheduleExecutionLog` recording for `.schedule.h`
// emission), and plain-language explanation in one place so adding a target feature does not
// require editing switches across multiple passes.

#include "hardware/Model.h"
#include "schedule/Schedule.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct FuncNode;

// Context passed to `TargetDirectiveHandler::explain_func` / `explain_stage`.
struct DirectiveExplainContext {
    const FuncNode &node;
    const FuncScheduleSpec &spec;
    const Target &target;
    const HardwareModel &hw_model;
    const std::vector<std::string> &storage_args;
};

struct TargetDirectiveHandler {
    TargetDirectiveKind kind = TargetDirectiveKind::SMEStreaming;
    const char *name = "";

    // Whether `allowed_mask` permits this directive (may require more than one directive bit).
    bool (*is_allowed)(uint64_t allowed_mask) = nullptr;

    // Whether using this directive prevents running with `Target::Profile`.
    bool (*is_profiler_incompatible)(const HardwareCapabilities &caps) = nullptr;

    // Validates a Func-level directive against target capabilities. Returns true to keep it.
    bool (*validate_func)(const TargetDirective &td, bool is_output, const HardwareCapabilities &caps) = nullptr;

    // Applies a Func-level directive to `f` and records executed ops into `exec_log`.
    void (*apply_func)(Func &f,
                       const TargetDirective &td,
                       bool is_output,
                       const Target &target,
                       int func_handle,
                       ScheduleExecutionLog *exec_log) = nullptr;

    // Applies a Stage-level directive to `stage` and records executed ops into `exec_log`.
    void (*apply_stage)(Stage &stage,
                        const TargetDirective &td,
                        const Target &target,
                        int target_handle,
                        int stage_index,
                        ScheduleExecutionLog *exec_log) = nullptr;

    // Returns a plain-language explanation sentence for a Func-level directive, or empty if unused.
    std::string (*explain_func)(const TargetDirective &td, const DirectiveExplainContext &ctx) = nullptr;

    // Returns a plain-language stage fact phrase for a Stage-level directive, or empty if unused.
    std::string (*explain_stage)(const TargetDirective &td, const DirectiveExplainContext &ctx) = nullptr;
};

class TargetDirectiveRegistry {
public:
    static const TargetDirectiveRegistry &instance();

    const TargetDirectiveHandler *find(TargetDirectiveKind kind) const;

    bool is_allowed(const TargetDirective &td, uint64_t allowed_mask) const;
    bool is_profiler_incompatible(const TargetDirective &td, const HardwareCapabilities &caps) const;

    // Applies all Func-level target directives to `f`.
    void apply_func_directives(Func &f,
                               const FuncScheduleSpec &spec,
                               bool is_output,
                               const Target &target,
                               int func_handle = -1,
                               ScheduleExecutionLog *exec_log = nullptr) const;

    // Applies all Stage-level target directives to `stage`.
    void apply_stage_directives(Stage &stage,
                                const StageScheduleSpec &st,
                                const Target &target,
                                int target_handle = -1,
                                int stage_index = 0,
                                ScheduleExecutionLog *exec_log = nullptr) const;

    // Appends plain-language Func-level directive explanations to `parts_out`.
    void explain_func_directives(const DirectiveExplainContext &ctx,
                                 std::vector<std::string> &parts_out) const;

    // Appends plain-language Stage-level directive facts to `facts_out`.
    void explain_stage_directives(const StageScheduleSpec &st,
                                  const DirectiveExplainContext &ctx,
                                  std::vector<std::string> &facts_out) const;

    // Returns the effective `MemoryType` for `spec`, honoring `StoreInTile` when `memory_type == Auto`.
    MemoryType effective_memory_type(const FuncScheduleSpec &spec) const;

private:
    TargetDirectiveRegistry();
    std::vector<TargetDirectiveHandler> handlers_;
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_DIRECTIVES_H
