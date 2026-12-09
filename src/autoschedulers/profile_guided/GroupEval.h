#ifndef HALIDE_PROFILE_GUIDED_GROUP_EVAL_H
#define HALIDE_PROFILE_GUIDED_GROUP_EVAL_H

#include "Analyzer.h"
#include "DecisionLog.h"
#include "HardwareProfile.h"
#include "Options.h"
#include "SandboxedRunner.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"

#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Partitions `tree` into fusion groups. A group is one Func realized at root (its sink) plus every
// Func computed inside the sink's loop nest; inlined Funcs join each group that reads them.
// `external_producer_indices` are the other groups' sinks the group reads (through inlined Funcs
// too), which `try_build_isolated_subpipeline` replaces with input buffers.
std::vector<Subgraph> partition_into_groups(const FuncGraphInfo &dag, const ScheduleTree &tree);

struct GroupMeasurement {
    std::vector<std::string> sinks;
    int num_funcs = 0;
    bool succeeded = false;
    double wall_ms = 0.0;
    double compile_sec = 0.0;
    // Bytes of sinks that are intermediates of the full pipeline, which allocates them on every
    // call (isolated timing writes them into a preallocated buffer instead).
    int64_t intermediate_bytes = 0;
    std::string error;
};

struct GroupingMeasurement {
    std::string label;
    bool whole_succeeded = false;
    double whole_ms = 0.0;
    double whole_compile_sec = 0.0;
    std::string whole_error;
    double alloc_ns_per_byte = 0.0;
    double gpu_launch_ns = 0.0;
    std::vector<GroupMeasurement> groups;
    double sum_group_ms() const;
    // Sum of group times plus per-call intermediate allocation and extra GPU launch costs.
    double predicted_whole_ms() const;
    bool all_groups_succeeded() const;
};

// Per-call cost of a large intermediate buffer on `target` beyond computing it (CPU first-touch
// page faults or unpooled GPU device-buffer allocations such as Metal `MTLBuffer`s), measured once
// per process with a producer/consumer micro-pipeline.
double intermediate_alloc_ns_per_byte(const Target &target);

// Per-kernel dispatch overhead (ns) on GPU targets, measured once per process with a tiny 1-kernel
// vs 2-kernel micro-pipeline; 0 on CPU targets.
double gpu_kernel_launch_ns(const Target &target);

// Sustained ALU+load throughput (ops/ns, counted like `OpCounts::total_alu_ops() + loads`) of
// parallel vectorized CPU or tiled GPU stencil code on cache/L2-resident data, measured once per
// process with a 3x3 float stencil.
double sustained_stencil_gops(const Target &target);

// Sustained STREAM-scale DRAM bandwidth (GB/s) on `target` over a working set exceeding
// `llc_bytes`, measured once per process with a parallel vectorized / GPU-tiled scale kernel.
double sustained_dram_bandwidth_gbps(const Target &target, uint64_t llc_bytes = 0);

// Times `tree` on the whole pipeline and each of its groups in isolation (in-process, RunGen
// protocol, no profiler), keeping the fastest of `rounds` interleaved measurements of each.
GroupingMeasurement measure_grouping(const Pipeline &pipeline,
                                     const FuncGraphInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     const std::string &label,
                                     int rounds = 1);

// Spike G1: does the sum of isolated group times predict whole-pipeline time? Measures `tree`
// and `num_variants` regroupings of it (random non-root Funcs promoted to root on CPU or GPU),
// and writes all measurements as JSON to `out_path`.
void run_group_additivity_experiment(const Pipeline &pipeline,
                                     const FuncGraphInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     int num_variants,
                                     const std::string &out_path);

// Measures isolated per-group runtimes (plus intermediate allocation and GPU launch overhead)
// for `tree` when sampling `Target::Profile` counters are unavailable (GPU, SME2, or >=22-node
// CPU graphs), attributing each group's measured time onto `out_metrics` and optional `dlog`.
bool measure_group_profile_metrics(const Pipeline &pipeline,
                                   const FuncGraphInfo &dag,
                                   const ScheduleTree &tree,
                                   const Target &target,
                                   const HardwareProfile &hw,
                                   const Options &options,
                                   BudgetTimer &timer,
                                   double reserve_sec,
                                   int &total_evals,
                                   std::map<std::string, FuncProfileMetrics> &out_metrics,
                                   DecisionLog *dlog = nullptr);

// Generates legalized Group-and-Measure structural neighbor schedules from `base_tree`:
//   1. Pairwise producer->consumer group merges (`Inline`, tile `ComputeAt` / `GPUShared`, and
//      CPU monotonic `StoreAtComputeAt` sliding windows) ordered by intermediate boundary bytes,
//   2. Per-edge data-dependent gather `SplitCone` (`clone_in`) decompositions (`local_laplacian`),
//   3. 4D `(x, y, z, c)` slice-dimension pyramid hoisting (`lens_blur`).
std::vector<ScheduleTree> generate_group_structural_candidates(const FuncGraphInfo &dag,
                                                               const TraceReport *trace,
                                                               const ScheduleTree &base_tree,
                                                               const Target &target,
                                                               const HardwareProfile &hw,
                                                               const TuningConfig &tuning);

// Bytes allocated per call for group sink `sink_index` when it is an intermediate (0 for outputs):
// the region the schedule computes, including RoundUp tails.
int64_t intermediate_sink_bytes(const FuncGraphInfo &dag, const ScheduleTree &tree, int sink_index);

// Times `tree` on the whole pipeline (fastest of `rounds`) and writes the time, compile time and
// the intermediate bytes it allocates per call as JSON to `out_path` (`experiment=time`).
void run_time_experiment(const Pipeline &pipeline,
                         const FuncGraphInfo &dag,
                         const ScheduleTree &tree,
                         const Target &target,
                         const HardwareProfile &hw,
                         const Options &options,
                         int rounds,
                         const std::string &out_path);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_GROUP_EVAL_H
