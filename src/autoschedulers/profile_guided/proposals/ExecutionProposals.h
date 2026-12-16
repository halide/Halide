#ifndef HALIDE_PROFILE_GUIDED_PROPOSALS_EXECUTION_PROPOSALS_H
#define HALIDE_PROFILE_GUIDED_PROPOSALS_EXECUTION_PROPOSALS_H

// Execution-hint and storage-layout proposals (`TuneExecution`, `ReorderStorage`).

#include "proposals/Proposals.h"

#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Generates execution-hint proposals for `TuneExecution`.
//
// What it does:
//   - Seed phase (CUDA): caps per-thread registers (`.cuda_max_registers`) on up to two
//     high-register-pressure root kernels (contractions, high unroll, or high ALU density).
//   - CEGAR phase: attaches fast-path `.specialize()` guards for runtime extents/strides,
//     disables boundary loop partitioning (`never_partition_all`) on stencil/clamped bottlenecks,
//     injects CPU `.prefetch()` for L1-exceeding `ComputeRoot` producers, and sweeps CUDA
//     register-cap candidates on the hottest root kernel.
// How it does it:
//   - Emits plain-data `TargetDirective`, `NeverPartition`, and `Prefetch` proposals via
//     `Builders.h`, and runs `synthesize_fast_path_guards` to build a guarded `PrebuiltTree`.
// Results:
//   - Appends zero or more `Proposal`s to `out` targeting `ScheduleLock::Stages` or
//     `ScheduleLock::Storage` with provenance `<TuneExecution>:<Variant>`.
void make_tune_execution_proposals(const TacticContext &ctx,
                                   const ScheduleTree &base_tree,
                                   std::vector<Proposal> &out);

// Generates storage-order and inner-loop swap proposals for `ReorderStorage`.
//
// What it does:
//   - On CEGAR bottlenecks with non-zero gather/scatter telemetry, transposes intermediate
//     storage layouts (planar <-> interleaved/transposed) and swaps the two innermost loops
//     (re-vectorizing the new innermost axis when legal).
//   - Across cuts, aligns `ComputeRoot` producer storage order to put a consumer's
//     `preferred_reuse_lane_dim` innermost for unit-stride SIMD/coalesced loads.
// How it does it:
//   - Inspects per-Func profile metrics and `FuncNode::preferred_reuse_lane_dim`, then emits
//     plain-data `StorageLayout` and `StageLoops` proposals via `Builders.h`.
// Results:
//   - Appends zero or more `Proposal`s to `out` with provenance
//     `ReorderStorage:GatherScatterLayout` or `ReorderStorage:AlignStorage`.
void make_reorder_storage_proposals(const TacticContext &ctx,
                                    const ScheduleTree &base_tree,
                                    std::vector<Proposal> &out);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PROPOSALS_EXECUTION_PROPOSALS_H
