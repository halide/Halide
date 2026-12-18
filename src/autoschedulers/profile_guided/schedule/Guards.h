#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_GUARDS_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_GUARDS_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Synthesizes up to 6 fast-path parameter guards from the estimates of `dag.inferred_args` that
// the algorithm uses structurally (`dag.structural_scalar_params`, `dag.estimated_int_scalar_bounds`,
// and `dag.structural_buffer_dims`):
//   1. small scalar integer parameters (`p == est` for structural scalars in [1, 128], or
//      `p <= est` for estimated `RDom` / `clamp` interval scalar bounds when opted in),
//   2. small input buffer dims (`buf.dim(d).min() == m && buf.dim(d).extent() == e`, extent <= 16;
//      a 4-D buffer's dim 0 with extent <= 2 is guarded to extent 1),
//   3. `buf.dim(1).stride() == 1` when dim 0 is guarded to extent 1,
//   4. larger input dims that are multiples of 16 (`extent % 16 == 0`).
// The guards are stored as baseline `GuardAtom`s on `stage_specializations` of every non-extern
// output without `compute_with`, when there are at most 2 subgraphs and no `.async()` producers.
// Applying them as one `.specialize()` lets `Simplify` and LLVM constant-fold the guarded values
// on the hot path while the unspecialized fallback still handles any input.
// Side effects: Populates baseline `stage_specializations` on eligible output `FuncScheduleSpec`s.
void synthesize_fast_path_guards(ScheduleTree &tree,
                                 const FuncGraphInfo &dag,
                                 const GrammarConfig &gtune);

// Synthesizes the post-search polymorphic execution envelope on CPU root outputs when
// `tuning.grammar.enable_polymorphic_envelopes` is enabled:
//   1. runs `synthesize_fast_path_guards` for scalar, modulus, and phase-parity guards,
//   2. gates outer `Parallel` splits on symbolic spatial dimensions with `WorkGatedParallel`
//      at the `HardwareModel` parallel-payoff threshold, and
//   3. attaches flat 1-level `StageSpecialization` fast paths (planar vs. interleaved `HWC`
//      on unconstrained 3D `W x H x C` interfaces, or width-tiered `ShiftInwards` vs.
//      `GuardWithIf` on symbolic inner vector dimensions).
void synthesize_polymorphic_envelope(ScheduleTree &tree,
                                     const FuncGraphInfo &dag,
                                     const Target &target,
                                     const HardwareModel &hw_model,
                                     const TuningConfig &tuning);

// Returns `spec.stage_specializations` when specialization is legal on `spec` (non-extern,
// non-async, and not participating in `compute_with`).
std::vector<StageSpecialization> collect_effective_stage_specializations(const FuncScheduleSpec &spec,
                                                                         bool is_output,
                                                                         bool is_extern);

// Evaluates `atoms` against `pipeline`'s inferred parameters and `f.output_buffers()[0]`,
// returning the conjunctive predicate `Expr` (undefined if no atom applies) and optionally
// populating `resolved_atoms_out` with the validated `GuardAtom`s.
Expr evaluate_guard_atoms(const Pipeline &pipeline,
                          const Func &f,
                          const std::vector<GuardAtom> &atoms,
                          bool has_override,
                          std::vector<GuardAtom> *resolved_atoms_out = nullptr);

// Applies all `stage_override == std::nullopt` specializations onto `f`, skipping stages in
// `stages_with_user_specs`, and records executed `.specialize(cond)` operations into `exec_log`.
void apply_synthesized_guards_to_func(Pipeline &pipeline,
                                      Func &f,
                                      const FuncScheduleSpec &spec,
                                      bool is_output,
                                      int func_handle = -1,
                                      ScheduleExecutionLog *exec_log = nullptr,
                                      const std::set<int> *stages_with_user_specs = nullptr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_GUARDS_H
