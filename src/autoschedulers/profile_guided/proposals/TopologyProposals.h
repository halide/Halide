#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_TOPOLOGY_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_TOPOLOGY_PROPOSALS_H

// Stage 1 (`DecisionStage::Topology`) hierarchical topology decision tree (`TopologyTree`):
// coordinates whole-subgraph fusion lattices & sibling `compute_with` (`FuseSubgraph`),
// LCA placement (`PlaceFunc`), consumer-cone `clone_in` splitting (`SplitConsumers`),
// and multi-octave pyramid topology (`SchedulePyramid`).

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

void make_topology_proposals(const TacticContext &ctx,
                             const ScheduleTree &base_tree,
                             std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_TOPOLOGY_PROPOSALS_H
