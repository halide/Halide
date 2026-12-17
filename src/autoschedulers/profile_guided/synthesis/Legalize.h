#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_LEGALIZE_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_LEGALIZE_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Pairs independent sibling stages sharing common producers via compute_with.
void try_apply_sibling_compute_with(ScheduleTree &tree,
                                    const FuncGraphInfo &dag,
                                    const TraceReport *trace,
                                    const Subgraph &sg);
void try_apply_sibling_compute_with(ScheduleTree &tree,
                                    const FuncGraphInfo &dag,
                                    const TraceReport *trace,
                                    const Subgraph &sg,
                                    int max_output_peers);

// Builds a guaranteed-legal standalone ComputeRoot schedule for a single FuncNode.
FuncScheduleSpec build_safe_root_func_spec(const FuncNode &node,
                                           const TraceReport *trace,
                                           const Target &target,
                                           const HardwareProfile &hw,
                                           const GrammarConfig &gtune = GrammarConfig{});

// Hardware binding & legality validator/repairer: normalizes every Func's placement and storage,
// demotes illegal loop bindings, rebuilds illegal Funcs as safe roots, and drops or repairs
// directives (async, prefetch, specialize, virtual nodes, compute_with, bound_extent) that the
// final loop nests cannot support.
void legalize_schedule(ScheduleTree &tree,
                       const FuncGraphInfo &dag,
                       const TraceReport *trace,
                       const Target &target,
                       const HardwareProfile &hw,
                       const TuningConfig &tuning = TuningConfig{},
                       const std::set<std::string> *dirty_funcs = nullptr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_LEGALIZE_H
