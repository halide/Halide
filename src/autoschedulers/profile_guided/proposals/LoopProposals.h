#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_LOOP_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_LOOP_PROPOSALS_H

// Loop-nest tiling, coarsening, folding, vectorization, and tail-strategy proposals (`TuneLoops`).

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Generates loop-nest shape, coarsening, folding, and CEGAR tuning proposals for `TuneLoops`.
//
// What it does:
//   - Seed/GroupMerge phase:
//     * `SlidingRingFold`: adds explicit power-of-two `fold_storage` (and optional `.async()`
//       overlap on CPU) to `StoreAtComputeAt` sliding windows.
//     * `CacheBlockTiling` (CPU): toggles between L1D-sized 2D tiles and 1D scanline strips.
//     * `GpuThreadCoarsening` (GPU): applies 2x2 per-thread coarsening within register caps.
//     * `TransposeScanTiling`: co-tiles sequential scan + transpose pairs into double-vectorized
//       CPU strips or warp-lane GPU `Heap` scans with bank-conflict-free `GPUShared` transposes.
//     * `InvertBroadcast` (CPU): inverts outer broadcast dims of 4D roots inside parallel strips.
//   - CEGAR phase (bottleneck-directed):
//     * `UtilizationAndTail`: fuses outer serial/parallel loops, switches `GuardWithIf` tails to
//       `ShiftInwards`, and aligns buffers to cache-line multiples on underutilized CPU stages.
//     * `VectorAndLocality`: hoists scalarized producers, trims over-wide vector splits to native
//       SIMD lanes, and sub-tiles low-ALU/byte X loops into L2 chunks.
//     * `TileAndUnroll`: halves/doubles X and Y tile split factors (re-syncing `GPUShared`
//       children) and sweeps inner unroll factors `{1, 2, 4}`.
// How it does it:
//   - Uses `Simulation`, `Tiling`, and `synthesis/Rewrites` (`set_split_factor`, `set_stage_loops`,
//     `place_sliding_window`) plus plain-data `Builders.h` helpers.
// Results:
//   - Appends zero or more `Proposal`s to `out` tagged with `TuneLoops:<Variant>` provenance
//     and appropriate `ScheduleLock` masks.
void make_tune_loops_proposals(const TacticContext &ctx,
                               const ScheduleTree &base_tree,
                               std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_LOOP_PROPOSALS_H
