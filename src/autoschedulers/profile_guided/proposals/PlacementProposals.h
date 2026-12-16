#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_PLACEMENT_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_PLACEMENT_PROPOSALS_H

// Placement-lattice proposals (`PlaceFunc`): GroupMerge, RecomputeOrStore, BottleneckInline,
// OutwardHoist, InwardFusion, LcaLadderStep, and RootParallelFuse.

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Generates 1D placement-lattice navigation proposals (`Inline <-> InnerLoop <->
// StoreAtComputeAt <-> OuterTile <-> ComputeRoot`) for `PlaceFunc`.
//
// What it does:
//   - Seed/GroupMerge phase: ranks largest `ComputeRoot` producers and proposes inlining cheap
//     producers or merging single-host producers into `GPUShared` (GPU), per-tile `ComputeAt`,
//     or folded `SlidingRing` windows (CPU); also emits analytical `RecomputeOrStore` inlines.
//   - CEGAR phase (bottleneck-directed):
//     * `BottleneckInline`: inlines small low-fanout profiled bottlenecks.
//     * `OutwardHoist`: hoists over-recomputed `ComputeAt` producers one loop outward to
//       `StoreAtComputeAt` or all the way to `ComputeRoot` (preserving nested producers).
//     * `InwardFusion`: pushes low-growth producers deeper inside their consumer loop nest
//       (promoting to `Stack` when small) or fuses single-consumer roots into outer loops.
//     * `LcaLadderStep`: steps attached producers outward/inward along the host's loop ladder.
//     * `RootParallelFuse`: fuses single-consumer roots into their consumer's parallel/block loop.
// How it does it:
//   - Emits plain-data `Inline`, `ComputeAt` (with `RetileAfterPlace` / `RetileGpuShared` flags),
//     `SlidingWindow`, and `RootKeepLoops` proposals via `Builders.h`, sized against
//     `estimates/Estimates` budgets and `root_materialization_ns`.
// Results:
//   - Appends zero or more `Proposal`s to `out` ordered by estimated savings / rewrite priority
//     with provenance `PlaceFunc:<Variant>`.
void make_place_func_proposals(const TacticContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_PLACEMENT_PROPOSALS_H
