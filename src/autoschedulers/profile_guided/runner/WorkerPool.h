#ifndef HALIDE_PROFILE_GUIDED_RUNNER_WORKER_POOL_H
#define HALIDE_PROFILE_GUIDED_RUNNER_WORKER_POOL_H

#include "runner/Runner.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct WorkerPoolConfig {
    std::string worker_bin;
    int num_workers = 1;
    uint64_t memory_limit_bytes = 0;
    // Longest a compiled candidate may spend in warmup + timing before it is treated as hung.
    double exec_timeout_sec = 16.0;
};

struct WorkerPoolBatch {
    std::string hlpipe_path;
    // Identity of (serialized pipeline, parameter records, target, hardware profile). Workers keep
    // loaded pipelines keyed by it, so consecutive batches on the same pipeline skip
    // deserialization, DAG analysis and input-bounds inference.
    uint64_t pipeline_key = 0;
    std::vector<std::string> requests;  // one `pgas_worker_request_v1` text per candidate
};

// Evaluates `batch` on a process-wide pool of persistent `halide_profile_guided_worker --serve` processes.
// Every idle worker compiles the next candidate concurrently; whenever one finishes compiling, all
// other workers are suspended while it is timed, so measurements never compete with compilation.
// A new compile starts only while the median compile time observed for this pipeline still fits
// in `budget_sec`; a compile already running may finish past it (up to the run deadline set by
// `begin_worker_pool_run`), since killing it would discard the work. A crash, OOM or hang only
// costs the candidate in flight; the worker is replaced on demand.
// Returns std::nullopt when no worker process can be started (callers fall back to in-process).
std::optional<std::vector<CandidateRunResult>> evaluate_on_worker_pool(const WorkerPoolConfig &config,
                                                                       const WorkerPoolBatch &batch,
                                                                       double budget_sec,
                                                                       bool enforce_batch_hard_cap = false);

// Starts an autoscheduling run: no compile may outlive `budget_sec` from now.
void begin_worker_pool_run(double budget_sec);

// Terminates all pooled workers and forgets per-run state. Called when a run finishes.
void shutdown_worker_pool();

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_RUNNER_WORKER_POOL_H
