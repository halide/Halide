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

// Synthesizes up to 6 fast-path parameter guards from the estimates of `dag.inferred_args` that
// the algorithm uses structurally (`dag.structural_scalar_params` / `structural_buffer_dims`):
//   1. small scalar integer parameters (`p == est`, for estimates in [1, 128]),
//   2. small input buffer dims (`buf.dim(d).min() == m && buf.dim(d).extent() == e`, extent <= 16;
//      a 4-D buffer's dim 0 with extent <= 2 is guarded to extent 1),
//   3. `buf.dim(1).stride() == 1` when dim 0 is guarded to extent 1,
//   4. larger input dims that are multiples of 16 (`extent % 16 == 0`).
// The guards are stored in `param_guards` of every non-extern output without `compute_with`, and
// only when there are at most 2 subgraphs and no `.async()` producers. Applying them as one
// `.specialize()` lets `Simplify` and LLVM constant-fold the guarded values on the hot path while
// the unspecialized fallback still handles any input.
// Side effects: Populates `param_guards` on eligible output `FuncScheduleSpec`s.
void synthesize_fast_path_guards(ScheduleTree &tree,
                                 const FuncGraphInfo &dag,
                                 const GrammarTuningConfig &gtune);

// Builds the conjunction of `spec.param_guards` (against `pipeline`'s parameters) and
// `spec.specializations` (against `f.output_buffers()`), skipping guards that do not apply to the
// live parameters, and calls `f.specialize(cond)` when anything remains.
// Side effects: Adds a specialization to `f`.
void apply_synthesized_guards_to_func(Pipeline &pipeline,
                                      Func &f,
                                      const FuncScheduleSpec &spec,
                                      bool is_output);

// Emits the `.schedule.h` equivalent of `apply_synthesized_guards_to_func` for Func `fc`.
// Side effects: Appends a C++ block to `body_out`.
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
