#ifndef HALIDE_PROFILE_GUIDED_TACTICS_BEAM_SEARCH_H
#define HALIDE_PROFILE_GUIDED_TACTICS_BEAM_SEARCH_H

// Stage-stratified analytical tactic beam search (`Topology -> Residency -> Mapping -> Envelope`):
// expands canonical seeds top-down across `DecisionStage`s and chains multi-stage refinements
// using the fast `ScheduleState` / `ScheduleEstimate` oracle (zero LLVM compiles).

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

// Analytical multi-step tactic beam search.
//
// What it does:
//   - Expands an initial set of canonical `seeds` by chaining orthogonal tactics from `registry`
//     up to `cfg.max_depth` steps without invoking LLVM or hardware workers.
// How it does it:
//   - Runs `registry.propose_legal_moves` at each beam frontier, filters by capacity feasibility,
//     scores intermediate trees with `simulated_objective_ns`, and retains the top `beam_width`
//     diverse states per depth (allocating `depth0_share` of `max_expansions` to depth-1 moves).
// Results:
//   - Returns deduplicated composite `ScheduleMove`s sorted ascending by analytical objective
//     (excluding the input `seeds` themselves) for Phase 2 analytical pruning (`search/Pruner`).
std::vector<ScheduleMove> expand_tactical_beam(const TacticContext &ctx,
                                               const std::vector<ScheduleTree> &seeds,
                                               const TacticRegistry &registry,
                                               const TacticalBeamConfig &cfg = TacticalBeamConfig{});

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TACTICS_BEAM_SEARCH_H
