#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_RESIDENCY_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_RESIDENCY_PROPOSALS_H

// Stage 2 (`DecisionStage::Residency`) single-walk memory-tier promotion, `.in()` / `.in().in()` /
// `cp.async` / RVar-slice / gather operand staging (`StageOperand`), and storage layout alignment
// (`ReorderStorage`).

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Returns true when `WrapEdge` staging `vn` on `node` (anchored at `anchor`) satisfies the
// hardware alignment, identity-wrapper, and transfer-width prerequisites for GPU `cp.async`
// (`MemoryType::GPUSharedAsync`). Shared with `ResidencyTree::diagnose_missed`.
bool wrap_edge_supports_async_copy(const FuncNode &node,
                                   const FuncNode *anchor,
                                   const StagingSpec &vn,
                                   const HardwareCapabilities &caps);

void make_residency_proposals(const TacticContext &ctx,
                              const ScheduleTree &base_tree,
                              std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_RESIDENCY_PROPOSALS_H
