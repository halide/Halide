#ifndef HALIDE_PROFILE_GUIDED_FUSION_DP_H
#define HALIDE_PROFILE_GUIDED_FUSION_DP_H

#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "ScheduleTree.h"
#include "TuningConfig.h"

#include <cstdint>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Roofline-driven Dynamic Programming partitioner over soft DAG edges (Module 2).
// Objective:
//   Replaces static Phase 1 motif/octave/hop cut heuristics with physical Roofline cost
//   comparison between fusing `u -> v` inside L1/L2/L3/`GPUShared` tiles (including halo
//   recomputation and folded ring buffers) versus materializing `u` at `ComputeRoot`
//   (paying full-domain DRAM read+write bytes plus parallel/kernel launch latency).
// Side effects:
//   Sets `is_structural_cut` and `cut_reason` on `dag.nodes` strictly where either:
//     (a) Halide semantics require a root boundary (`pipeline_output`, `extern_stage`,
//         0-pure-dim sequential recurrence, or unbounded global scatter), or
//     (b) Roofline DP proves `Cost(u @ root) < Cost(u @ consumer_tile)` across capacity-feasible
//         hardware tiles `(C_L1, C_L2, C_Shared)`.
void solve_fusion_dp_cuts(const Target &target,
                          const HardwareProfile &hw,
                          const TuningConfig &tuning,
                          DAGInfo &dag);

// Evaluates the physical Roofline inequality for keeping producer `node` fused at tile box
// `prop_outer_box` across `n_host_tasks` tiles vs. checkpointing `node` at `ComputeRoot`:
//   `ExtraComputeTime(apron) + TileMemTime <= SavedDRAMRoundTrip + SavedLaunchOverhead`.
// Returns true iff checkpointing at `ComputeRoot` is strictly cheaper (or capacity-required)
// than keeping the producer fused in the current trapezoidal tile/ring segment.
// Pure function with no side effects.
bool should_checkpoint_trapezoid_by_roofline(const DAGInfo &dag,
                                             const FuncNode &node,
                                             uint64_t outer_box_bytes,
                                             uint64_t base_box_bytes,
                                             uint64_t n_host_tasks,
                                             const Target &target,
                                             const HardwareProfile &hw,
                                             const GrammarTuningConfig &gtune);

// Checks whether a data-dependent gather edge `producer -> consumer` has a provably bounded
// per-tile `Internal::box_required` neighborhood (e.g., clamped bokeh disk or bilateral grid
// lookup) that fits within `shared_or_l1_budget` with `>= min_reuse` byte reuse, allowing
// `ScheduleGraph` `WrapEdge` (`f.in(consumers)`) staging into `GPUShared` or L1 `Stack`.
bool can_stage_bounded_gather_halo(const DAGInfo &dag,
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

#endif  // HALIDE_PROFILE_GUIDED_FUSION_DP_H
