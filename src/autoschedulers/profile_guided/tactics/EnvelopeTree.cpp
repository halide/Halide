#include "proposals/EnvelopeProposals.h"
#include "tactics/TacticSupport.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

const TacticDef envelope_tree_tactic{
    "EnvelopeTree",
    TacticTrigger::Seed | TacticTrigger::CegarPhase | TacticTrigger::ComputeBound |
        TacticTrigger::MemoryBound | TacticTrigger::LaunchBound,
    make_envelope_proposals,
    nullptr,
    nullptr,
    DecisionStage::Envelope};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
