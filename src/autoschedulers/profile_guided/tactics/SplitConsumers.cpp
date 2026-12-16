#include "proposals/SplitProposals.h"
#include "tactics/TacticSupport.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

std::string diagnose_missed(const ExplainContext &ctx, int func_idx) {
    return sparse_gather_diagnostic(ctx, func_idx);
}

}  // namespace

const TacticDef split_consumers_tactic{
    "SplitConsumers",
    TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase |
        TacticTrigger::GatherScatter | TacticTrigger::MemoryBound | TacticTrigger::LaunchBound,
    make_split_consumers_proposals,
    nullptr,
    diagnose_missed};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
