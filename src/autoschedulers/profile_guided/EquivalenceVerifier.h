#ifndef HALIDE_PROFILE_GUIDED_EQUIVALENCE_VERIFIER_H
#define HALIDE_PROFILE_GUIDED_EQUIVALENCE_VERIFIER_H

#include "Analyzer.h"
#include "Options.h"
#include "ScheduleTree.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct EquivalenceResult {
    bool equivalent = false;
    double max_abs_err = 0.0;
    double max_rel_err = 0.0;
    std::string mismatch_detail;
};

// Returns true if any stage in `tree` enables `allow_race_conditions`.
bool has_unsafe_race_directive(const ScheduleTree &tree);

// Verifies numerical equivalence of `candidate` against an unscheduled/conservative
// reference execution on proxy or representative inputs: bit-exact for integer/boolean
// outputs, and NaN/Inf parity + reduction-scaled IEEE-754 tolerances for floats.
EquivalenceResult verify_numerical_equivalence(const Pipeline &reference_pipeline,
                                               const ScheduleTree &candidate,
                                               const FuncGraphInfo &dag,
                                               const Target &target,
                                               const Options &options);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_EQUIVALENCE_VERIFIER_H
