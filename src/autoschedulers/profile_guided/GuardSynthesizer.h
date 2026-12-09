#ifndef HALIDE_PROFILE_GUIDED_GUARD_SYNTHESIZER_H
#define HALIDE_PROFILE_GUIDED_GUARD_SYNTHESIZER_H

#include "Analyzer.h"
#include "HardwareProfile.h"
#include "JsonParser.h"
#include "ScheduleTree.h"
#include "TuningConfig.h"

#include <iosfwd>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Synthesizes a semantics-preserving conjunctive fast-path `.specialize(cond)` guard set on root
// realized stages of `tree` from `dag.inferred_args` and `root_bounds` estimates:
//   1. Scalar integer parameters bounding `RDom` extents, coordinate divisors, or clamps (`p == est`),
//   2. Small constant-like input buffer extents (`buf.dim(d).min() == m && buf.dim(d).extent() == e`),
//   3. Contiguous stride collapse across unit-extent leading dimensions (`buf.dim(1).stride() == 1`),
//   4. Output small-channel equality and SIMD/warp inner-tile divisibility guards.
// Objective: Enables Halide's `Simplify` (`scoped_truth`) and LLVM to constant-fold dynamic `RDom`
// loops, eliminate integer-division/gather address math, and upgrade inner tails to `RoundUp` on
// the hot path while keeping an exact unspecialized fallback for arbitrary runtime inputs.
// Side effects: Populates `param_guards` and `specializations` on eligible root `FuncScheduleSpec`s.
void synthesize_fast_path_guards(ScheduleTree &tree,
                                 const FuncGraphInfo &dag,
                                 const Target &target,
                                 const HardwareProfile &hw,
                                 const GrammarTuningConfig &gtune);

// Builds the conjunctive runtime `Expr` for `spec.param_guards` and `spec.specializations` against
// live `pipeline` parameters and `f.output_buffers()`, and applies `.specialize(cond)` (upgrading
// safe inner vector splits to `TailStrategy::RoundUp` inside the specialized branch).
// Side effects: Mutates `f`'s stage schedule in `pipeline`.
void apply_synthesized_guards_to_func(Pipeline &pipeline,
                                      Func &f,
                                      const FuncScheduleSpec &spec,
                                      bool is_output);

// Emits standalone C++ `.schedule.h` code applying `spec.param_guards` and `spec.specializations`
// onto `fc` using `Halide::Internal::infer_arguments` and `OutputImageParam` accessors.
// Side effects: Appends C++ block to `body_out`.
void emit_synthesized_guards_cpp(const FuncScheduleSpec &spec,
                                 const std::string &fc,
                                 bool is_output,
                                 bool is_extern,
                                 std::ostringstream &body_out);

// JSON serialization and deserialization helpers for `ParamGuardSpec`.
void write_param_guards_json(std::ostream &oss, const std::vector<ParamGuardSpec> &guards);
std::vector<ParamGuardSpec> parse_param_guards_json(const std::vector<JsonValue> &arr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_GUARD_SYNTHESIZER_H
