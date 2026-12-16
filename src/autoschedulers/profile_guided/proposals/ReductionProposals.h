#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_REDUCTION_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_REDUCTION_PROPOSALS_H

// Reduction & contraction proposals (`ParallelizeReduction`, `TileReduction`).

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Generates parallelization proposals for reductions and scatters (`ParallelizeReduction`).
//
// What it does:
//   - `ScatterPrivatization`: wraps scatter-update roots with `SelfWrapRoot` in `Stack` (CPU)
//     or `GPUShared` (GPU) to privatize histogram bins per task; on CPU also emits a coupled
//     variant cloning cheap shared producers per row into `Stack`.
//   - `RFactor`: factors associative update `RVar`s whose pure parallelism falls below hardware
//     concurrency (`effective_threads` on CPU, `2 * warp_width` on GPU).
//   - `Atomic`: parallelizes associative, commutative update stages using hardware atomics.
//   - `WarpLaneScatter` (GPU): maps compact scatter updates (<= 1024 bins) onto warp-wide
//     `GPULane` + `GPUBlock` atomic reductions.
// How it does it:
//   - Queries `StageAlgebra` scatter/associativity flags and `HardwareCapabilities` atomic/lane
//     support, emitting plain-data `SelfWrapper`, `RFactor`, `StageLoops`, and `PrebuiltTree`
//     proposals via `Builders.h` and `synthesis/Reduction`.
// Results:
//   - Appends zero or more `Proposal`s to `out` with provenance `ParallelizeReduction:<Variant>`.
void make_parallelize_reduction_proposals(const TacticContext &ctx,
                                          const ScheduleTree &base_tree,
                                          std::vector<Proposal> &out);

// Generates contraction, matrix-unit, and accumulator-blocking proposals (`TileReduction`).
//
// What it does:
//   - Hardware units: enables ARM SME2 streaming SIMD (`StreamingSIMD`) on large vectorizable
//     stages and maps constant tile-divisible bilinear contractions onto `MemoryType::Tile`
//     cooperative matrix units (`CUDA WMMA`, `Metal simdgroup_matrix`, `x86 AMX` with VNNI RHS).
//   - `AccumulatorBlocking`: blocks contractions into register-capacity-derived micro-tiles
//     (`uc x ux x uy` on CPU, optionally fused into a pointwise epilogue with a coupled `Stack`
//     RVar producer cone; `cx x cy` per-thread register tiles on GPU).
//   - `RVarChunking`: splits long contraction `RVar`s (>= 32) into `rvar_stage_chunk_size` panels.
//   - `BlockRegisterAccumulator` (GPU): promotes thread-private contraction accumulators to
//     block-level `MemoryType::Register` with cooperative `GPUShared` operand staging.
// How it does it:
//   - Uses `HardwareCapabilities::matching_units_for_stage`, `synthesis/TensorTiler` register
//     solvers + MMA stage synthesis, `synthesis/Reduction`, and `synthesis/StorageGPU`.
// Results:
//   - Appends zero or more `Proposal`s to `out` with provenance `TileReduction:<Variant>`.
void make_tile_reduction_proposals(const TacticContext &ctx,
                                   const ScheduleTree &base_tree,
                                   std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_REDUCTION_PROPOSALS_H
