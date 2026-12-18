#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_STAGING_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_STAGING_H

// Lowers `StagingSpec` entries (`WrapEdge`, `SelfWrapRoot`, `SplitCone`, `FactorReduction`),
// including explicit `wrapper_stages` and recursive N-hop `nested_stagings`, onto live Halide
// `Pipeline` `Func` handles and records the executed operations into `ScheduleExecutionLog`.

#include "schedule/Schedule.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Minimum GPU threads per `SelfWrapRoot` wrapper block along `x`, and along the scatter dim of a
// multi-D scatter.
inline constexpr int kSelfWrapMinGpuThreads = 16;
inline constexpr int kSelfWrapMinScatterThreads = 8;

using StagingHoistResolver = std::function<std::string(const std::string &, const std::string &)>;

// Staging specs using GPU shared memory only apply on GPU targets, and `Stack` ones only on CPU.
inline bool staging_applies_to_target(const StagingSpec &vn, const Target &target) {
    const bool is_gpu_mem = (vn.memory_type == MemoryType::GPUShared ||
                             vn.memory_type == MemoryType::GPUSharedAsync);
    return !((is_gpu_mem && !target.has_gpu_feature()) ||
             (vn.memory_type == MemoryType::Stack && target.has_gpu_feature()));
}

// Returns true when `spec` will apply a non-tile `SelfWrapRoot` wrapper around `f` on `target`
// (so `f`'s own outer `Parallel` / `GPUBlock` loops become serial inside the wrapper).
bool will_apply_self_wrap_root(const Func &f,
                               const FuncScheduleSpec &spec,
                               const std::map<std::string, Func> &name_to_func,
                               const Target &target);

// Applies all `StagingSpec` entries (`WrapEdge`, `SelfWrapRoot`, `SplitCone`, `FactorReduction`)
// attached to `spec` onto live `Pipeline` `Func` handles after base stage and placement directives
// are set, recording executed operations into `exec_log` when non-null.
void apply_staging_to_pipeline(
    Func &f,
    const FuncScheduleSpec &spec,
    std::vector<Func> &clone_handles,
    std::map<int, Func> &rfactor_handles,
    const std::map<std::string, Func> &name_to_func,
    const Target &target,
    int func_handle = -1,
    const std::vector<int> *clone_handle_ids = nullptr,
    const std::map<int, int> *rfactor_handle_ids = nullptr,
    const std::map<std::string, int> *name_to_handle = nullptr,
    ScheduleExecutionLog *exec_log = nullptr,
    const StagingHoistResolver &custom_hoist_resolver = {});

// Creates pre-split `Func::clone_in` handles for any `StagingKind::SplitCone` entries on `funcs`
// before Pass 1 mutates producer stage splits.
std::vector<std::vector<Func>> create_clone_handles(
    const std::vector<FuncScheduleSpec> &funcs,
    std::vector<Func> &idx_to_func,
    const std::map<std::string, Func> &name_to_func,
    const std::vector<size_t> *emit_order = nullptr,
    const std::vector<int> *idx_to_handle = nullptr,
    const std::map<std::string, int> *name_to_handle = nullptr,
    std::vector<std::vector<int>> *clone_handle_ids_out = nullptr,
    ScheduleExecutionLog *exec_log = nullptr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_STAGING_H
