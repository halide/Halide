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

// Evaluates a single candidate ScheduleTree either in-process (ProfilerScope +
// custom_malloc byte cap + custom_error) or inside an isolated `halide_profile_guided_worker`
// subprocess (Windows CreateProcess + JobObject / POSIX posix_spawn + setrlimit),
// or via `RemoteHook` when `options.exec_hook` is configured.
//
// When `collect_profile_counters` is true, compiles with `Target::Profile` (200 us
// sampling interval) and populates `func_metrics` with exact `halide_profiler_func_stats`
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

// Returns true when `target` can be JIT-compiled and executed on the local host
// (verifying OS/arch/ABI, CPU ISA extensions, and GPU/accelerator runtime availability
// without aborting on unsupported cross-target device runtimes).
// Extent the full pipeline computes for each pure dim of `spec`'s pure stage when the required
// extent is `required[d]`: `RoundUp` splits round it up to a multiple of their factor (nested
// splits compound), other tails compute exactly the required extent. Fusing outer loops does not
// change the computed region; a split of a fused loop is treated as exact.
std::vector<int64_t> round_up_computed_extents(const FuncScheduleSpec &spec,
                                               const std::vector<std::string> &pure_args,
                                               const std::vector<int64_t> &required);

bool can_host_jit_execute(const Target &target, std::string *reason_out = nullptr);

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

// Evaluates a batch of candidates while amortizing pipeline serialization, worker
// process startup, and input bounds inference across the entire batch. Preserves
// full OS worker isolation and flushes per-candidate results incrementally so
// mid-batch crashes/OOMs/timeouts are isolated to the offending candidate.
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
// single-threaded; on CPU, 8 workers on 16 cores left searches noisier than 4 for reasons not yet
// identified -- prior CPU load alone was ruled out). Never more than half the physical cores.
int effective_compile_workers(const Options &options, const HardwareProfile &hw, const Target &target);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SANDBOXED_RUNNER_H
