#ifndef HALIDE_PROFILE_GUIDED_RUNNER_DISPATCH_H
#define HALIDE_PROFILE_GUIDED_RUNNER_DISPATCH_H

// Plugin-side candidate evaluation dispatch across `WorkerPool`, `RemoteHook`, and in-process
// execution (`runner/Runner.h`).

#include "runner/Runner.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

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

#endif  // HALIDE_PROFILE_GUIDED_RUNNER_DISPATCH_H
