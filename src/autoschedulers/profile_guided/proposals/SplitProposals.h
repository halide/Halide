#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_SPLIT_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_SPLIT_PROPOSALS_H

// Consumer-cone splitting proposals (`SplitConsumers`): sparse-gather cone splits,
// disjoint-consumer cone splits, and CEGAR soft-cut cloning.

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Generates `.clone_in()` consumer-cone splitting proposals for `SplitConsumers`.
//
// What it does:
//   - Seed/GroupMerge phase (`GatherSplitCone`, `CloneInlinedStencil`, `GatherInlineLargeHub`):
//     * Inlines producers whose every consumer performs a sparse data-dependent gather.
//     * Clones sparse-gather or dense-stencil consumer paths into per-host `SplitCone` buffers
//       so sparse paths stay inlined while stencil paths reuse local sliding windows.
//     * Splits cheap multi-subgraph CPU producers feeding scatter/reduction stages into
//       per-scanline `Stack` clones while inlining the base producer.
//   - CEGAR phase (`CloneSoftCut`, `CloneSoftCutInline`):
//     * Dissolves multi-consumer soft cuts whose analytical recompute cost is lower than DRAM
//       round-trip cost (`(m - 1) * ALU < ridge * (m + 1) * bytes_per_point`) by cloning
//       secondary branches into each host and fusing or inlining the primary branch.
// How it does it:
//   - Uses `Dataflow` gather/clone queries, `estimates/Estimates::estimate_clone_footprint_bytes`,
//     and a per-host `SplitConeCapacityTracker` guarding `GPUShared`/L2 byte budgets before
//     calling `synthesis/Rewrites::add_clone_in`.
// Results:
//   - Appends zero or more `Proposal`s to `out` with provenance `SplitConsumers:<Variant>`.
void make_split_consumers_proposals(const TacticContext &ctx,
                                    const ScheduleTree &base_tree,
                                    std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_SPLIT_PROPOSALS_H
