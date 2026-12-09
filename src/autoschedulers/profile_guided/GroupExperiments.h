#ifndef HALIDE_PROFILE_GUIDED_GROUP_EXPERIMENTS_H
#define HALIDE_PROFILE_GUIDED_GROUP_EXPERIMENTS_H

// Offline timing experiments over fusion groups (`autoscheduler.experiment=...`): whole-pipeline
// timing and the group-additivity study behind `measure_group_profile_metrics`.

#include "Analyzer.h"
#include "HardwareProfile.h"
#include "Options.h"
#include "ScheduleTree.h"

#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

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

// Group additivity: does the sum of isolated group times predict whole-pipeline time? Measures `tree`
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

#endif  // HALIDE_PROFILE_GUIDED_GROUP_EXPERIMENTS_H
