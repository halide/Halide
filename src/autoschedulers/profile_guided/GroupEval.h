#ifndef HALIDE_PROFILE_GUIDED_GROUP_EVAL_H
#define HALIDE_PROFILE_GUIDED_GROUP_EVAL_H

#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "Options.h"
#include "ScheduleTree.h"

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
std::vector<Subgraph> partition_into_groups(const DAGInfo &dag, const ScheduleTree &tree);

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
    std::vector<GroupMeasurement> groups;
    double sum_group_ms() const;
    // Sum of group times plus the per-call cost of allocating every intermediate sink.
    double predicted_whole_ms() const;
    bool all_groups_succeeded() const;
};

// Per-call cost of a large heap intermediate on `target` beyond computing it (first-touch page
// faults of a fresh allocation; on Windows ~160 ns/KB), measured once per process with a
// producer/consumer micro-pipeline. 0 on GPU targets, whose runtimes reuse device allocations.
double intermediate_alloc_ns_per_byte(const Target &target);

// Sustained ALU+load throughput (ops/ns, counted like `OpCounts::total_alu_ops() + loads`) of
// parallel vectorized stencil code on cache-resident data, measured once per process with a 3x3
// float stencil. 0 on GPU targets.
double sustained_stencil_gops(const Target &target);

// Times `tree` on the whole pipeline and each of its groups in isolation (in-process, RunGen
// protocol, no profiler), keeping the fastest of `rounds` interleaved measurements of each.
GroupingMeasurement measure_grouping(const Pipeline &pipeline,
                                     const DAGInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     const std::string &label,
                                     int rounds = 1);

// Spike G1: does the sum of isolated group times predict whole-pipeline time? Measures `tree`
// and `num_variants` regroupings of it (random non-root Funcs promoted to root, CPU only), and
// writes all measurements as JSON to `out_path`.
void run_group_additivity_experiment(const Pipeline &pipeline,
                                     const DAGInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     int num_variants,
                                     const std::string &out_path);

// Bytes allocated per call for group sink `sink_index` when it is an intermediate (0 for outputs):
// the region the schedule computes, including RoundUp tails.
int64_t intermediate_sink_bytes(const DAGInfo &dag, const ScheduleTree &tree, int sink_index);

// Times `tree` on the whole pipeline (fastest of `rounds`) and writes the time, compile time and
// the intermediate bytes it allocates per call as JSON to `out_path` (`experiment=time`).
void run_time_experiment(const Pipeline &pipeline,
                         const DAGInfo &dag,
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
