#ifndef HALIDE_PROFILE_GUIDED_ISO_SEARCH_H
#define HALIDE_PROFILE_GUIDED_ISO_SEARCH_H

#include "Analyzer.h"
#include "HardwareProfile.h"
#include "ScheduleTree.h"
#include "TuningConfig.h"

#include <cstdint>
#include <map>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Equivalence class of structurally isomorphic subgraphs sharing identical AST op profiles,
// stage ranks, incoming edge stencil/resampling footprints, and hardware cache-residency regime
// (L1, L2, or DRAM), allowing PGAS to tune one representative micro-kernel and transfer the
// winning schedule template to all isomorphic peers in O(1) time (Module 4).
struct SubgraphIsoGroup {
    uint64_t signature_hash = 0;
    int representative_sg = 0;
    std::vector<int> member_subgraphs;
};

// Partitions `subgraphs` into canonical structural isomorphism classes modulo spatial extent
// (separating L1-resident, L2-resident, and DRAM-streaming working-set tiers so coarse apex
// pyramid octaves never inherit streaming DRAM schedules from full-resolution octaves).
// Pure function with no side effects.
std::vector<SubgraphIsoGroup> build_subgraph_isomorphism_groups(
    const FuncGraphInfo &dag,
    const std::vector<Subgraph> &subgraphs,
    const HardwareProfile &hw);

// Transfers the winning candidate configuration at `rep_pool[winning_rep_variant]` onto
// isomorphic peer subgraph `peer_sg` by matching normalized structural schedule traits
// (placement pattern, memory types, fold/stage flags, and relative split/unroll structure)
// within `peer_pool`. Returns the best matching variant index in `peer_pool`.
// Pure function with no side effects.
int transfer_isomorphic_winner_variant(const FuncGraphInfo &dag,
                                       const Subgraph &rep_sg,
                                       const ScheduleTree &rep_winner,
                                       const Subgraph &peer_sg,
                                       const std::vector<ScheduleTree> &peer_pool);

// Computes two-rung Asynchronous Successive Halving (ASHA) budgets and candidate counts:
//   - Rung 1 screens up to `rung1_count` diverse candidates with minimal warmup/epochs (`1/1`),
//   - Rung 2 promotes the top `ceil(rung1_count / eta)` empirical survivors for calibrated
//     multi-epoch profiling.
struct ASHABudgetPlan {
    int rung1_candidates = 12;
    int rung2_survivors = 4;
    int rung1_profile_runs = 1;
    int rung1_warmup_runs = 1;
    double rung1_budget_fraction = 0.55;
};

ASHABudgetPlan plan_asha_rungs(int pool_size,
                               int requested_candidates,
                               int base_profile_runs,
                               int base_warmup_runs,
                               double available_sec);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ISO_SEARCH_H
