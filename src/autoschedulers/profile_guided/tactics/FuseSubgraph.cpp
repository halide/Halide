#include "proposals/FusionProposals.h"
#include "tactics/TacticSupport.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

const TacticDef fuse_subgraph_tactic{
    "FuseSubgraph",
    TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase |
        TacticTrigger::LaunchBound | TacticTrigger::MemoryBound,
    make_fuse_subgraph_proposals,
    nullptr,
    nullptr};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
