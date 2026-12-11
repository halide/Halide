#ifndef HALIDE_PROFILE_GUIDED_ANALYSIS_FUSION_H
#define HALIDE_PROFILE_GUIDED_ANALYSIS_FUSION_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

#include <cstdint>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Chooses structural cuts (`FuncNode::is_structural_cut` / `cut_reason`) with a single
// reverse-topological pass of rules over `dag.nodes`, followed on GPU by splitting oversized
// subgraphs. Rules cover semantic boundaries Halide requires (outputs, extern stages, global
// scatters, pure-dim-free recurrences), data-dependent gathers, multi-scale pyramid boundaries,
// coarse upsample sources, tiny invariant tables, and a large-graph compile-budget cut.
void solve_fusion_cuts(const Target &target,
                       const HardwareProfile &hw,
                       const TuningConfig &tuning,
                       FuncGraphInfo &dag);

// Evaluates the physical Roofline inequality for keeping producer `node` fused at tile box
// `prop_outer_box` across `n_host_tasks` tiles vs. checkpointing `node` at `ComputeRoot`:
//   `ExtraComputeTime(apron) + TileMemTime <= SavedDRAMRoundTrip + SavedLaunchOverhead`.
// Returns true iff checkpointing at `ComputeRoot` is strictly cheaper (or capacity-required)
// than keeping the producer fused in the current trapezoidal tile/ring segment.
// Pure function with no side effects.
bool should_checkpoint_trapezoid_by_roofline(const FuncNode &node,
                                             uint64_t outer_box_bytes,
                                             uint64_t base_box_bytes,
                                             uint64_t n_host_tasks,
                                             const Target &target,
                                             const HardwareProfile &hw,
                                             const GrammarConfig &gtune);

// Checks whether a data-dependent gather edge `producer -> consumer` has a provably bounded
// per-tile `Internal::box_required` neighborhood (e.g., clamped bokeh disk or bilateral grid
// lookup) that fits within `shared_or_l1_budget` with `>= min_reuse` byte reuse, allowing
// `WrapEdge` virtual-node (`f.in(consumers)`) staging into `GPUShared` or L1 `Stack`.
bool can_stage_bounded_gather_halo(const FuncGraphInfo &dag,
                                   const FuncNode &producer,
                                   const FuncNode &consumer,
                                   const std::vector<int64_t> &consumer_tile_box,
                                   uint64_t shared_or_l1_budget,
                                   double min_reuse,
                                   std::vector<int64_t> *halo_box_out = nullptr,
                                   uint64_t *halo_bytes_out = nullptr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ANALYSIS_FUSION_H
