#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_PYRAMID_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_PYRAMID_PROPOSALS_H

// Multi-octave pyramid proposals (`SchedulePyramid`): 4D slice hoisting, CPU (x, c, y) octave
// layout alignment, and resolution-adaptive GPU octave scheduling.

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Generates multi-octave image-pyramid proposals for `SchedulePyramid`.
//
// What it does:
//   - GPU (`GpuOctaveSchedule`): coordinates all multi-octave pyramid roots with resolution-
//     adaptive `(bx, by)` block shapes (8x8 on coarse octaves, 16x8 mid, 16x16 + 2x2 coarsening
//     on fine octaves) and enables `never_partition_all` to avoid `PartitionLoops` IR blowup.
//   - CPU (`SliceHoist` / `SliceHoistOctave1`): detects slice-independent 4D pyramid cones
//     whose 2D octave slices fit within half of LLC, fuses outer `(z, c)` into `pg_zc_par`, and
//     hoists the entire octave cone inside `pg_zc_par` (plus an octave-1 variant that inlines
//     octave 0 to avoid full-resolution DRAM traffic).
//   - CPU (`CpuOctaveLayout`): sets `never_partition_all` on pyramid octaves and aligns 3D
//     octaves to row-interleaved `(x, c, y)` storage, reordering outer-channel loops inside `y`
//     and re-anchoring attached children when needed.
// How it does it:
//   - Activates only when `dag.max_pyramid_depth >= 2`; inspects `FuncNode::pyramid_octave`
//     and `HardwareModel::memory` LLC budgets, synthesizing coordinated multi-Func `PrebuiltTree`
//     candidates via `synthesis/Rewrites` and `synthesis/Tiling`.
// Results:
//   - Appends zero or more `Proposal`s to `out` with provenance
//     `SchedulePyramid:GpuOctaveSchedule`, `SchedulePyramid:SliceHoist[Octave1]`, or
//     `SchedulePyramid:CpuOctaveLayout`.
void make_schedule_pyramid_proposals(const TacticContext &ctx,
                                     const ScheduleTree &base_tree,
                                     std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_PYRAMID_PROPOSALS_H
