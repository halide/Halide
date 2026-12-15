#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_DIRECTIVES_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_DIRECTIVES_H

// Central registry for backend-specific `TargetDirective` handlers. Each directive registers its
// legality checks, Halide lowering, `.schedule.h` emission, and plain-language explanation in one
// place so adding a target feature does not require editing switches across multiple passes.

#include "hardware/Model.h"
#include "schedule/Schedule.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct FuncNode;

// Context passed to `TargetDirectiveHandler::emit_func_cpp`.
struct FuncDirectiveEmitContext {
    bool is_output = false;
    const std::vector<std::string> &pure_args;
    const Target &target;
    std::function<bool(const std::string &)> has_storage_dim;
    std::function<std::string(const std::string &, bool)> var_ref;
};

// Context passed to `TargetDirectiveHandler::emit_stage_cpp`.
struct StageDirectiveEmitContext {
    const Target &target;
    // Returns `{found, is_rvar}` for a simulated loop variable on this stage.
    std::function<std::pair<bool, bool>(const std::string &)> lookup_dim;
    std::function<std::string(const std::string &, bool)> var_ref;
};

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

    // Applies a Func-level directive to `f`.
    void (*apply_func)(Func &f, const TargetDirective &td, bool is_output, const Target &target) = nullptr;

    // Applies a Stage-level directive to `stage`.
    void (*apply_stage)(Stage &stage, const TargetDirective &td, const Target &target) = nullptr;

    // Appends `.schedule.h` method-chain calls for a Func-level directive.
    void (*emit_func_cpp)(const TargetDirective &td, const FuncDirectiveEmitContext &ctx, std::vector<std::string> &chain_out) = nullptr;

    // Appends `.schedule.h` method-chain calls for a Stage-level directive. Returns true if emitted.
    bool (*emit_stage_cpp)(const TargetDirective &td, const StageDirectiveEmitContext &ctx, std::vector<std::string> &chain_out) = nullptr;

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

    // Applies all Func-level target directives (plus the `gpu_max_registers` mirror field) to `f`.
    void apply_func_directives(Func &f,
                               const FuncScheduleSpec &spec,
                               bool is_output,
                               const Target &target) const;

    // Applies all Stage-level target directives (plus the `sme_streaming_var` mirror field) to `stage`.
    void apply_stage_directives(Stage &stage,
                                const StageScheduleSpec &st,
                                const Target &target) const;

    // Emits `.schedule.h` method calls for all Func-level target directives (plus the mirror fields).
    void emit_func_directives_cpp(const FuncScheduleSpec &spec,
                                  const FuncDirectiveEmitContext &ctx,
                                  std::vector<std::string> &chain_out) const;

    // Emits `.schedule.h` method calls for all Stage-level target directives (plus the mirror fields).
    // Returns true if any directive was emitted.
    bool emit_stage_directives_cpp(const StageScheduleSpec &st,
                                   const StageDirectiveEmitContext &ctx,
                                   std::vector<std::string> &chain_out) const;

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
