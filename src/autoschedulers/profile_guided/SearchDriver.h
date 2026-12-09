#ifndef HALIDE_PROFILE_GUIDED_SEARCH_DRIVER_H
#define HALIDE_PROFILE_GUIDED_SEARCH_DRIVER_H

#include "Analyzer.h"
#include "DecisionLog.h"
#include "EquivalenceVerifier.h"
#include "HardwareProfile.h"
#include "Options.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Runs the search after Phase 1 analysis and returns the winning ScheduleTree:
//   - resolves `ScheduleMode::Auto` and prepares the lifted seed (profiling it in Refine mode),
//   - Phase 2: enumerates and analytically prunes candidates per subgraph,
//   - on targets that cannot run locally (and no `exec_hook`), returns the grafted rank-0
//     Roofline candidates without measuring,
//   - otherwise runs the measured stages in SearchPipeline.h (subgraph screening, group
//     merges, bottleneck CEGAR, guard confirmation and Phase 5 equivalence verification).
// `summary_comment_out` receives the `// PGAS Summary: ...` line for the emitted schedule.
ScheduleTree run_search(const Pipeline &pipeline,
                        const FuncGraphInfo &dag,
                        const TraceReport &trace,
                        const Target &target,
                        const HardwareProfile &hw,
                        const Options &options,
                        BudgetTimer &timer,
                        std::string *summary_comment_out = nullptr,
                        const ScheduleTree *lifted_schedule = nullptr,
                        int num_lifted_touched = 0,
                        int num_nontrivial_funcs = 0,
                        DecisionLog *decision_log = nullptr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_DRIVER_H
