#ifndef HALIDE_PROFILE_GUIDED_ANALYSIS_RECOMPUTE_H
#define HALIDE_PROFILE_GUIDED_ANALYSIS_RECOMPUTE_H

#include "analysis/Analyzer.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Sets `FuncNode::prefer_inline` on every inlinable single-stage Func, other than structural cuts
// and pyramid levels, whose recomputation inside its consumers is estimated to cost less than
// materializing it at root. Partitioning then merges such a Func into a consumer's subgraph instead
// of cutting it when it is shared across subgraphs. Nodes are visited consumers first, so a Func's
// evaluation count accounts for consumers that are themselves inlined.
void mark_cheaper_to_recompute(const Target &target,
                               const HardwareProfile &hw,
                               FuncGraphInfo &dag,
                               const PrunerConfig &prune_cfg = PrunerConfig{});

// Rewrites `ComputeRoot` placements of `prefer_inline` Funcs to `ComputeInline` when no other Func
// is computed, stored, fused, or prefetched relative to them, and returns the number rewritten.
// Placements locked by the caller are kept. `tree.funcs` must be index-aligned with `dag.nodes`;
// the caller normalizes the rewritten specs (`apply_hardware_binding_and_legality`).
int inline_cheaper_to_recompute(ScheduleTree &tree, const FuncGraphInfo &dag);

// True when no Func in `tree` is computed, stored, fused, or prefetched relative to `func_name`.
bool nothing_anchored_to(const ScheduleTree &tree, const std::string &func_name);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ANALYSIS_RECOMPUTE_H
