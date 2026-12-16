#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_STAGING_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_STAGING_PROPOSALS_H

// Memory-hierarchy operand staging and tier-promotion proposals (`StageOperand`).

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Returns true when `WrapEdge` staging `vn` on `node` (anchored at `anchor`) satisfies the
// hardware alignment, identity-wrapper, and transfer-width prerequisites for GPU `cp.async`
// (`MemoryType::GPUSharedAsync`). Shared with `StageOperand::diagnose_missed`.
bool wrap_edge_supports_async_copy(const FuncNode &node,
                                   const FuncNode *anchor,
                                   const StagingSpec &vn,
                                   const HardwareCapabilities &caps);

// Generates memory-tier promotion and operand-staging proposals for `StageOperand`.
//
// What it does:
//   - `MemoryTierPromotion`: promotes nested `ComputeAt(..., Auto)` tiles fitting budget to
//     `MemoryType::Stack` (CPU) or `MemoryType::GPUShared` (GPU).
//   - `EdgeOperand`: stages reused single-consumer inputs/producers via `.in(consumer)` in
//     `Stack` (CPU) or `GPUShared` / `GPUSharedAsync` (GPU).
//   - `ChainSharedStaging` / `ChainDoubleStageRegister` (GPU): uniformly stages deep 2D
//     AllRoot stencil chains into halo-aligned `GPUShared` (`.in()`) and optional `Register`
//     double-staging (`.in().in()`).
//   - `RVarSlice` / `CoupledRVarCone`: stages `RVar`-bound producers (and recursively their
//     private upstream cones) inside outer or inner serial `RVar` loops.
//   - `ExternalGather`: stages coarse upsampled or multi-site gathered bricks into `Stack`/`GPUShared`.
//   - `AsyncSharedCopy` (GPU): upgrades eligible `GPUShared` `.in()` panels to `cp.async`.
//   - `DoubleStageRegister` (GPU): attaches per-thread `Register` load staging onto `GPUShared`
//     wrappers or `ComputeAt` tiles.
// How it does it:
//   - Computes exact loop/RVar-sliced producer boxes via `Simulation` + `Dataflow`, verifies
//     footprints against `HardwareModel::memory` budgets, and synthesizes `WrapEdge` specs via
//     `synthesis/StorageGPU::synthesize_edge_staging_spec` and `synthesis/Rewrites`.
// Results:
//   - Appends zero or more `Proposal`s to `out` with provenance `StageOperand:<Variant>`.
void make_stage_operand_proposals(const TacticContext &ctx,
                                  const ScheduleTree &base_tree,
                                  std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_STAGING_PROPOSALS_H
