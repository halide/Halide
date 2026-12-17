#ifndef HALIDE_PROFILE_GUIDED_RUNNER_BINDINGS_H
#define HALIDE_PROFILE_GUIDED_RUNNER_BINDINGS_H

#include "Config.h"
#include "analysis/Analyzer.h"

#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Pipeline cloning, parameter binding, and input/output buffer preparation shared by proxy
// tracing, candidate benchmarking (plugin and worker), equivalence checking, and the schedule cache.

// RAII guard that temporarily binds input Buffers and scalar Params on a Pipeline's
// inferred Parameter handles and restores their exact original state on destruction.
class ScopedParameterBindings {
    struct SavedParam {
        Parameter param;
        Buffer<> old_buffer;
        bool had_scalar = false;
        halide_scalar_value_t old_scalar{};
    };
    std::vector<SavedParam> saved_;

public:
    ScopedParameterBindings() = default;
    explicit ScopedParameterBindings(const Pipeline &p);
    ~ScopedParameterBindings();

    ScopedParameterBindings(const ScopedParameterBindings &) = delete;
    ScopedParameterBindings &operator=(const ScopedParameterBindings &) = delete;
    ScopedParameterBindings(ScopedParameterBindings &&other) noexcept;
    ScopedParameterBindings &operator=(ScopedParameterBindings &&other) noexcept;

    void restore();
};

struct PreparedPipelineIO {
    std::map<std::string, Buffer<>> input_buffers;
    std::vector<Buffer<>> output_buffers;  // Flattened across Pipeline::outputs() and Tuple elements
};

// No-op Halide JIT print handler to silence noisy bounds-query / proxy-trace stdout output.
inline void quiet_jit_print(JITUserContext *, const char *) {
}

// Deep-copies all Functions in src and resets all FuncSchedule/StageSchedule state to clean defaults.
Pipeline clone_unscheduled_pipeline(const Pipeline &src);

// Resets mutable FuncSchedule/StageSchedule state in-place on `pipeline` while preserving
// `bounds()`, `estimates()`, `requirements()`, `jit_externs()`, and (by default) any
// user-declared `Definition::specializations()` / `specialize_fail()` branches.
void reset_pipeline_schedules_in_place(Pipeline &pipeline, bool preserve_specializations = true);

// Allocates output buffers for the pipeline (either downscaled pyramid-safe proxy extents or
// full estimated/input_spec extents), binds scalar parameters, runs infer_input_bounds to size
// unbound input buffers legally, and populates inputs with deterministic multi-regime values.
// Caller must hold a ScopedParameterBindings guard while calling this and realizing `pipeline`.
PreparedPipelineIO prepare_pipeline_io(Pipeline &pipeline,
                                       const FuncGraphInfo &dag,
                                       const Target &target,
                                       const Options &options,
                                       bool use_proxy_scale);

// Allocates and populates pipeline input/output buffers for polymorphic regime verification:
// either in interleaved `HWC` storage order `{2, 0, 1}` (for unconstrained 3D buffers with
// `C <= 4`) or at overridden spatial extents (e.g. `{17, 19}` when spatial dims are
// unconstrained, `dag.max_pyramid_depth <= 1`, and no constant-bound requirements conflict).
// Caller must hold a ScopedParameterBindings guard while calling this and realizing `pipeline`.
PreparedPipelineIO prepare_regime_pipeline_io(Pipeline &pipeline,
                                              const FuncGraphInfo &dag,
                                              const Target &target,
                                              const Options &options,
                                              bool interleaved_hwc,
                                              const std::vector<int> &spatial_override);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_RUNNER_BINDINGS_H
