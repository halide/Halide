#include "proposals/ExecutionProposals.h"
#include "tactics/TacticSupport.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

const TacticDef tune_execution_tactic{
    "TuneExecution",
    TacticTrigger::Seed | TacticTrigger::CegarPhase | TacticTrigger::ComputeBound |
        TacticTrigger::MemoryBound | TacticTrigger::LaunchBound,
    make_tune_execution_proposals,
    nullptr,
    nullptr};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
