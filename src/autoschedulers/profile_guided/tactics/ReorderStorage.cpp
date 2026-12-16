#include "proposals/ExecutionProposals.h"
#include "tactics/TacticSupport.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

const TacticDef reorder_storage_tactic{
    "ReorderStorage",
    TacticTrigger::CegarPhase | TacticTrigger::GatherScatter | TacticTrigger::MemoryBound,
    make_reorder_storage_proposals,
    nullptr,
    nullptr};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
