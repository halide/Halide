#ifndef HALIDE_PROFILE_GUIDED_TRACE_ANALYZER_H
#define HALIDE_PROFILE_GUIDED_TRACE_ANALYZER_H

#include "Analyzer.h"
#include "Options.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct FuncTraceSummary {
    std::string func_name;
    uint64_t loads = 0;
    uint64_t stores = 0;
    uint64_t realizations = 0;
    std::vector<int64_t> observed_min;
    std::vector<int64_t> observed_extent;
    double empirical_reuse_per_store = 1.0;
    int inner_load_stride_abs = 1;
    bool has_non_monotonic_access = false;
};

struct TraceReport {
    bool trace_succeeded = false;
    std::vector<int32_t> proxy_output_extents;
    std::map<std::string, FuncTraceSummary> func_summaries;
};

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

// Deep-copies all Functions in src and resets all FuncSchedule/StageSchedule state to clean defaults.
Pipeline clone_unscheduled_pipeline(const Pipeline &src);

// Resets mutable FuncSchedule/StageSchedule state in-place on `pipeline` while preserving
// `bounds()`, `estimates()`, `requirements()`, and `jit_externs()`. Used before re-applying
// a refined/partial winning `ScheduleTree` to an already-scheduled `Pipeline`.
void reset_pipeline_schedules_in_place(Pipeline &pipeline);

// Allocates output buffers for the pipeline (either downscaled pyramid-safe proxy extents or
// full estimated/input_spec extents), binds scalar parameters, runs infer_input_bounds to size
// unbound input buffers legally, and populates inputs with deterministic multi-regime values.
// Caller must hold a ScopedParameterBindings guard while calling this and realizing `pipeline`.
PreparedPipelineIO prepare_pipeline_io(Pipeline &pipeline,
                                       const FuncGraphInfo &dag,
                                       const Target &target,
                                       const Options &options,
                                       bool use_proxy_scale);

// Runs Phase 1 single-pass proxy tracing and refines dynamic bounds/reuse in `dag`.
TraceReport run_proxy_trace(const Pipeline &pipeline,
                            const Target &target,
                            const Options &options,
                            FuncGraphInfo &dag);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TRACE_ANALYZER_H
