#ifndef HALIDE_PROFILE_GUIDED_TACTICS_BEAM_SEARCH_H
#define HALIDE_PROFILE_GUIDED_TACTICS_BEAM_SEARCH_H

// Analytical multi-step tactic chaining: composes small orthogonal tactics from `TacticRegistry`
// up to depth `max_depth` using the fast `ScheduleState` oracle (zero LLVM compiles), so deep
// multi-step schedules emerge from simple tactics rather than monolithic recipes.

#include "tactics/Tactics.h"

#include <cstdint>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct TacticalBeamConfig {
    int max_depth = 2;
    int beam_width = 4;
    int max_expansions = 24;
    double depth0_share = 0.75;
    int depth1_rounds_per_tactic = 12;
    int depth2_rounds_per_tactic = 2;
    int subgraph_id = -1;
    uint32_t trigger_mask = TacticTrigger::Seed | TacticTrigger::GroupMerge;
};

// Expands `seeds` by chaining tactics from `registry` up to `cfg.max_depth` steps. Each legal,
// capacity-feasible intermediate state is scored via `estimate_schedule_objective_ns`. Returns
// deduplicated composite `ScheduleMove`s sorted ascending by analytical objective (excluding the
// input seeds themselves).
std::vector<ScheduleMove> expand_tactical_beam(const TacticalContext &ctx,
                                               const std::vector<ScheduleTree> &seeds,
                                               const TacticRegistry &registry,
                                               const TacticalBeamConfig &cfg = TacticalBeamConfig{});

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TACTICS_BEAM_SEARCH_H
