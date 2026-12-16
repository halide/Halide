#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_FUSION_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_FUSION_PROPOSALS_H

// Whole-subgraph vertical lattice fusion, chunked stencil chains, cascaded chains, and
// horizontal sibling `compute_with` fusion proposals (`FuseSubgraph`).

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Generates subgraph-wide vertical and horizontal fusion proposals for `FuseSubgraph`.
//
// What it does:
//   - Vertical fusion (Seed/GroupMerge): sweeps each target subgraph in reverse topological order
//     to produce full-subgraph variants:
//     * GPU: liveness-packed `GPUShared` + thread-private `Register` fusion (with/without
//       pointwise inlining, plus a `SharedHubs` variant that preserves multi-consumer hubs).
//     * CPU: `SlidingRing` and `OuterTileComputeAt` sweeps (with/without inlining),
//       `SharedCut` (keeping high-fanout hubs at root with sibling `compute_with`),
//       `ChunkedChain` (partitioning >=8-stage 2D stencil chains into L2 sliding chunks over
//       balanced 2D parallel tiles), and `CascadedChain` (anchoring small producers directly
//       inside realized intermediate consumers in `Stack`).
//   - Horizontal fusion (Seed/Cegar/MemoryBound/LaunchBound): fuses sibling producers via
//     `compute_with` and emits a co-scheduled operand-staging variant sharing one `.in()` tile.
// How it does it:
//   - Propagates exact reverse-topological required producer boxes via `Dataflow`, tracks live
//     `GPUShared` bytes with `SharedMemoryLivenessArena` and CPU L1/L2/Stack bytes against
//     `HardwareModel::memory` budgets, and applies lock-safe `synthesis/Rewrites` primitives.
// Results:
//   - Appends multi-Func `PrebuiltTree` `Proposal`s to `out` with provenance `FuseSubgraph`,
//     `FuseSubgraph:SharedHubs`, `FuseSubgraph:SharedCut`, `FuseSubgraph:ChunkedChain`,
//     `FuseSubgraph:CascadedChain`, `FuseSubgraph:FuseSiblings`, and
//     `FuseSubgraph:CoScheduledSiblingStaging`.
void make_fuse_subgraph_proposals(const TacticContext &ctx,
                                  const ScheduleTree &base_tree,
                                  std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_FUSION_PROPOSALS_H
