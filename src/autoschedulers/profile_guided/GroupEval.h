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

// Fusion groups of a `ScheduleTree` and per-group isolated timing used as profile metrics when
// sampling profiler counters are unavailable. Offline group experiments live in
// `GroupExperiments.h`, and calibration micro-benchmarks in `HardwareCalibration.h`.

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Partitions `tree` into fusion groups. A group is one Func realized at root (its sink) plus every
// Func computed inside the sink's loop nest; inlined Funcs join each group that reads them.
// `external_producer_indices` are the other groups' sinks the group reads (through inlined Funcs
// too), which `try_build_isolated_subpipeline` replaces with input buffers.
std::vector<Subgraph> partition_into_groups(const FuncGraphInfo &dag, const ScheduleTree &tree);

// `group_sinks` entry of a Func inlined into its readers' groups.
constexpr int kInlinedIntoGroups = -1;

// Index of the group sink each Func is realized under (the root-realized Func whose loop nest
// computes it), or `kInlinedIntoGroups`.
std::vector<int> group_sinks(const FuncGraphInfo &dag, const ScheduleTree &tree);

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

// Bytes allocated per call for group sink `sink_index` when it is an intermediate (0 for outputs):
// the region the schedule computes, including RoundUp tails.
int64_t intermediate_sink_bytes(const FuncGraphInfo &dag, const ScheduleTree &tree, int sink_index);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_GROUP_EVAL_H
