#ifndef HALIDE_PROFILE_GUIDED_SANDBOXED_RUNNER_H
#define HALIDE_PROFILE_GUIDED_SANDBOXED_RUNNER_H

#include "Analyzer.h"
#include "HardwareProfile.h"
#include "Options.h"
#include "ScheduleTree.h"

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

// Candidate evaluation. The plugin-side entry points (`evaluate_candidate`,
// `evaluate_candidates_batch`, `effective_compile_workers`) live in EvaluationDispatch.cpp; the
// rest, which `halide_profile_guided_worker` also links, live in CandidateRunner.cpp.

// Evaluates a single candidate ScheduleTree via `options.exec_hook` when configured, else inside a
// pooled `halide_profile_guided_worker` subprocess (Windows CreateProcess + Job Object; POSIX
// fork/exec + setrlimit, plus a phys_footprint watchdog on macOS), else in process (custom_malloc
// byte cap + custom_error).
//
// When `collect_profile_counters` is true, compiles with `Target::Profile` (sampling every
// `search.profiler_sleep_us`) and populates `func_metrics` with exact `halide_profiler_func_stats`
// counters. When false, compiles without `Target::Profile` to measure pure wall-clock
// execution time (preserving GPU async kernel overlap).
CandidateRunResult evaluate_candidate(const Pipeline &pipeline,
                                      const ScheduleTree &candidate,
                                      const FuncGraphInfo &dag,
                                      const Target &target,
                                      const HardwareProfile &hw,
                                      const Options &options,
                                      bool collect_profile_counters,
                                      double timeout_sec,
                                      int isolated_subgraph_id = -1);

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

// Extent the full pipeline computes for each pure dim of `spec`'s pure stage when the required
// extent is `required[d]`: `RoundUp` splits round it up to a multiple of their factor (nested
// splits compound), other tails compute exactly the required extent. Fusing outer loops does not
// change the computed region; a split of a fused loop is treated as exact.
std::vector<int64_t> round_up_computed_extents(const FuncScheduleSpec &spec,
                                               const std::vector<std::string> &pure_args,
                                               const std::vector<int64_t> &required);

// Returns true when `target` can be JIT-compiled and executed on the local host
// (verifying OS/arch/ABI, CPU ISA extensions, and GPU/accelerator runtime availability
// without aborting on unsupported cross-target device runtimes).
bool can_host_jit_execute(const Target &target, std::string *reason_out = nullptr);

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

// Evaluates a batch of candidates, amortizing pipeline serialization, worker startup, and input
// bounds inference across the batch (and, in the worker pool, across batches on the same
// pipeline). Candidates still run in separate worker processes, so a crash, OOM or timeout only
// fails the candidate in flight. `total_timeout_sec` bounds the batch; `enforce_batch_hard_cap`
// also abandons compiles still running shortly after it (see `evaluate_on_worker_pool`).
std::vector<CandidateRunResult> evaluate_candidates_batch(
    const Pipeline &pipeline,
    const std::vector<ScheduleTree> &candidates,
    const FuncGraphInfo &dag,
    const Target &target,
    const HardwareProfile &hw,
    const Options &options,
    bool collect_profile_counters,
    double total_timeout_sec,
    int isolated_subgraph_id = -1,
    bool enforce_batch_hard_cap = false);

// Number of candidates compiled concurrently: `search.parallel_compile_workers`, or when it is 0,
// half the physical cores for GPU targets and a quarter for CPU targets (each worker compiles
// single-threaded; more concurrent compiles make CPU timings noisier). Never more than half the
// physical cores.
int effective_compile_workers(const Options &options, const HardwareProfile &hw, const Target &target);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SANDBOXED_RUNNER_H
