#ifndef HALIDE_PROFILE_GUIDED_TOURNAMENT_SEARCH_H
#define HALIDE_PROFILE_GUIDED_TOURNAMENT_SEARCH_H

#include "Analyzer.h"
#include "DecisionLog.h"
#include "HardwareProfile.h"
#include "Options.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct EquivalenceResult {
    bool equivalent = true;
    double max_abs_err = 0.0;
    double max_rel_err = 0.0;
    std::string mismatch_detail;
};

// Verifies numerical equivalence of `candidate` against an unscheduled/conservative
// reference execution on proxy or representative inputs: bit-exact for integer/boolean
// outputs, and NaN/Inf parity + reduction-scaled IEEE-754 tolerances for floats.
EquivalenceResult verify_numerical_equivalence(const Pipeline &reference_pipeline,
                                               const ScheduleTree &candidate,
                                               const FuncGraphInfo &dag,
                                               const Target &target,
                                               const Options &options);

// Executes Phase 2 (Grammar + Analytical Pruning), Phase 3 (Simultaneous Subgraph
// Tournament + Skew-Aware Standalone Fallback + Grafting + Un-Profiled Timing),
// Phase 4 (Roofline-Regularized NNLS + Counter-Guided Coordinate Descent), and
// Phase 5 Equivalence Verification, returning a verified winning ScheduleTree.
ScheduleTree run_tournament_and_refinement(const Pipeline &pipeline,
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

#endif  // HALIDE_PROFILE_GUIDED_TOURNAMENT_SEARCH_H
