#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_ENVELOPE_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_ENVELOPE_PROPOSALS_H

// Stage 4 (`DecisionStage::Envelope`) codegen, occupancy, latency-hiding, and polymorphic
// specialization proposals (`EnvelopeTree`: `MaxRegisters`, `SpecializeGuards`,
// `PolymorphicEnvelope`, `NeverPartition`, `InjectPrefetch`).

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

void make_envelope_proposals(const TacticContext &ctx,
                             const ScheduleTree &base_tree,
                             std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_ENVELOPE_PROPOSALS_H
