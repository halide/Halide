#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_MAPPING_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_MAPPING_PROPOSALS_H

// Stage 3 (`DecisionStage::Mapping`) single-walk algebraic stage-mapping tree (`MappingTree`):
// classifies each stage into `Pure | Scan | Contraction | Scatter` and dispatches loop tiling
// (`TuneLoops`), hardware matrix/streaming compute units and register blocking (`TileReduction`),
// and reduction/scatter parallelization (`ParallelizeReduction`).

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

void make_mapping_proposals(const TacticContext &ctx,
                            const ScheduleTree &base_tree,
                            std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_MAPPING_PROPOSALS_H
