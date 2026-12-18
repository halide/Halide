#ifndef HALIDE_PROFILE_GUIDED_RUNNER_RUNNER_H
#define HALIDE_PROFILE_GUIDED_RUNNER_RUNNER_H

// Worker-side candidate compilation, RunGen-equivalent benchmarking, profiler counter
// collection, and isolated sub-pipeline construction. Linked into `halide_profile_guided_worker`
// as well as the plugin. Plugin-side dispatch lives in `runner/Dispatch.h`.

#include "Config.h"
#include "analysis/Analyzer.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct FuncProfileMetrics {
    std::string func_name;
    double time_ns = 0.0;
    uint64_t memory_peak = 0;
    uint64_t stack_peak = 0;
    uint64_t memory_total = 0;
    uint64_t num_allocs = 0;
    double avg_active_threads = 1.0;
    uint64_t parallel_loops = 0;
    uint64_t parallel_tasks = 0;
    uint64_t points_required_at_root = 0;
    uint64_t points_computed = 0;
    uint64_t scalar_loads = 0;
    uint64_t vector_loads = 0;
    uint64_t gathers = 0;
    uint64_t bytes_loaded = 0;
    uint64_t scalar_stores = 0;
    uint64_t vector_stores = 0;
    uint64_t scatters = 0;
    uint64_t bytes_stored = 0;
    uint64_t realizations = 0;
    uint64_t productions = 0;
    uint64_t points_required_at_realization = 0;
    uint64_t points_required_at_production = 0;
    uint64_t points_required_inwards = 0;
    uint64_t productions_if_inwards = 0;
    double device_copy_time_ns = 0.0;
    uint64_t device_copy_bytes = 0;
};

struct CandidateRunResult {
    bool succeeded = false;
    bool timed_out = false;
    bool out_of_memory = false;
    // Never run because the batch budget expired first (also sets `timed_out`); not an evaluation.
    bool budget_skipped = false;
    std::string error_message;

    double wall_time_ns = 0.0;
    double profiled_total_ns = 0.0;
    double compile_sec = 0.0;  // schedule application + lowering + JIT compilation
    uint64_t total_samples = 0;
    uint64_t memory_peak_bytes = 0;

    std::map<std::string, FuncProfileMetrics> func_metrics;

    std::string serialize_text() const;
    static CandidateRunResult deserialize_text(const std::string &text);
};

// Canonicalizes `candidate` into the schedule compiled for measurement: promotes safe
// `ShiftInwards`/`Auto` tails to `RoundUp`, and when `compile_specializations` is false on GPU or
// large CPU graphs, strips `.specialize()` branches, symbolic split expressions, and deep-CPU
// `PartitionLoops`.
ScheduleTree prepare_schedule_for_measurement(const ScheduleTree &candidate,
                                              const FuncGraphInfo &dag,
                                              const Target &base_target,
                                              bool compile_specializations);

// Resolves the concrete `Target` for compiling and measuring `candidate`, falling back to
// `get_target_from_environment()` only when `target.has_unknowns()` is true, stripping AOT/trace
// flags (`NoRuntime`, `NoBoundsQuery`, `Trace*`, `ProfileByTimer`), and enabling `Target::Profile`
// only when `collect_profile_counters` is true and `candidate` uses no profiler-incompatible
// features (e.g. ARM SME2 `.sme_streaming()`).
Target resolve_measurement_target(const ScheduleTree &candidate,
                                  const Target &target,
                                  bool collect_profile_counters);

// Direct in-process evaluation entry point (also invoked inside `halide_profile_guided_worker`).
// When `on_compiled_wait_for_go` is non-null, invokes it immediately after `compile_jit`
// completes and before warmup/timing epochs begin; returning false aborts execution cleanly.
CandidateRunResult evaluate_candidate_in_process(
    const Pipeline &pipeline,
    const ScheduleTree &candidate,
    const FuncGraphInfo &dag,
    const Target &target,
    const HardwareProfile &hw,
    const Options &options,
    bool collect_profile_counters,
    int isolated_subgraph_id = -1,
    bool reuse_bound_inputs = false,
    const std::function<bool()> &on_compiled_wait_for_go = nullptr);

// Returns true when `target` can be JIT-compiled and executed on the local host
// (verifying OS/arch/ABI, CPU ISA extensions, and GPU/accelerator runtime availability
// without aborting on unsupported cross-target device runtimes).
bool can_host_jit_execute(const Target &target, std::string *reason_out = nullptr);

// Compiles `candidate` once on host-JIT CPU targets and realizes it across applicable
// non-default runtime regimes (`TinyROI` `17x19` when spatial bounds are unconstrained and
// `dag.max_pyramid_depth == 0`, and `InterleavedHWC` when 3D `C <= 4` `stride(0)` is
// unconstrained), verifying zero Halide runtime errors and finite output values.
bool confirm_polymorphic_schedule_regimes(const Pipeline &pipeline,
                                          const FuncGraphInfo &dag,
                                          const ScheduleTree &candidate,
                                          const Target &target,
                                          const Options &options);

// True when a failed run's `error_message` reports a buffer access outside the bound input
// region (the shared input binding is too small for this candidate).
bool is_input_bounds_error_text(const std::string &error_message);

// True when subgraph `subgraph_id` of `dag` can be compiled as a standalone sub-pipeline whose
// upstream producers are input buffers; otherwise isolated evaluation falls back to the whole
// pipeline.
bool can_isolate_subgraph(const Pipeline &pipeline,
                          const FuncGraphInfo &dag,
                          const ScheduleTree &candidate,
                          int subgraph_id,
                          const Target &target,
                          const HardwareProfile &hw,
                          const TuningConfig &tuning);

// Builds the standalone sub-pipeline for subgraph `subgraph_id` of `dag` from `cloned_full` (an
// unscheduled clone of the full pipeline, whose Functions are modified in place): each external
// producer becomes a same-named pure Func over fresh `ImageParam`s (one per tuple element, returned
// in `*boundary_params_out`), and the subgraph's root cuts become the outputs. `*sub_dag_out` is
// re-analyzed but keeps the full DAG's root bounds, and `*sub_tree_out` is `candidate` remapped onto
// it. Returns false when the subgraph cannot be isolated.
bool try_build_isolated_subpipeline(Pipeline &cloned_full,
                                    const FuncGraphInfo &dag,
                                    const ScheduleTree &candidate,
                                    int subgraph_id,
                                    const Target &target,
                                    const HardwareProfile &hw,
                                    const TuningConfig &tuning,
                                    Pipeline *sub_pipe_out,
                                    FuncGraphInfo *sub_dag_out,
                                    ScheduleTree *sub_tree_out,
                                    std::vector<ImageParam> *boundary_params_out,
                                    std::map<std::string, std::string> *stand_in_to_orig_out = nullptr);

// Remaps `candidate` onto isolated sub-pipeline `sub_dag`: boundary stand-ins (keys of
// `stand_in_to_orig`) are inlined, keeping their `.in(consumer)` staging for consumers inside
// `sub_dag`; sub-pipeline outputs become compute_root; schedule anchors outside `sub_dag` are
// dropped. Returns false when a non-wrapper Func of `sub_dag` has no schedule in `candidate`.
bool remap_candidate_to_isolated_subgraph(const FuncGraphInfo &sub_dag,
                                          const std::map<std::string, std::string> &stand_in_to_orig,
                                          const ScheduleTree &candidate,
                                          ScheduleTree *sub_tree_out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_RUNNER_RUNNER_H
