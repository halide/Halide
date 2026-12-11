#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_STAGING_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_STAGING_H

// Lowers `StagingSpec` entries (`WrapEdge`, `SelfWrapRoot`, `SplitCone`, `FactorReduction`)
// attached to a `FuncScheduleSpec` onto live Halide `Pipeline` `Func` handles.
// `.schedule.h` C++ emission for staging specs lives in `schedule/Emitter.cpp`.

#include "schedule/Schedule.h"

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

// Staging specs using GPU shared memory only apply on GPU targets, and `Stack` ones only on CPU.
inline bool staging_applies_to_target(const StagingSpec &vn, const Target &target) {
    const bool is_gpu_mem = (vn.memory_type == MemoryType::GPUShared ||
                             vn.memory_type == MemoryType::GPUSharedAsync);
    return !((is_gpu_mem && !target.has_gpu_feature()) ||
             (vn.memory_type == MemoryType::Stack && target.has_gpu_feature()));
}

// Applies all `StagingSpec` entries (`WrapEdge`, `SelfWrapRoot`, `SplitCone`, `FactorReduction`)
// attached to `spec` onto live `Pipeline` `Func` handles after base stage and placement directives
// are set.
void apply_staging_to_pipeline(
    Func &f,
    const FuncScheduleSpec &spec,
    std::vector<Func> &clone_handles,
    std::map<int, Func> &rfactor_handles,
    const std::map<std::string, Func> &name_to_func,
    const Target &target);

// Creates pre-split `Func::clone_in` handles for any `StagingKind::SplitCone` entries on `funcs`
// before Pass 1 mutates producer stage splits.
std::vector<std::vector<Func>> create_clone_handles(
    const std::vector<FuncScheduleSpec> &funcs,
    std::vector<Func> &idx_to_func,
    const std::map<std::string, Func> &name_to_func);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_STAGING_H
