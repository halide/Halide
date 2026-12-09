#ifndef HALIDE_PROFILE_GUIDED_CANDIDATE_CONFIG_H
#define HALIDE_PROFILE_GUIDED_CANDIDATE_CONFIG_H

// Per-stage knobs the candidate grammar picks for one CPU or GPU schedule.

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

enum class DominanceLatticeLevel {
    AllRoot = 0,                // Top of lattice: materialize non-inline producers at ComputeRoot
    OuterTileComputeAt = 1,     // ComputeAt(l_outer): per-task tile/block buffer within L2 / GPUShared
    SlidingRing = 2,            // StoreAt(l_outer) + ComputeAt(l_inner): folded ring buffer within L2
    InnerSubtileComputeAt = 3,  // ComputeAt(l_inner): L1D / register sub-tile buffer
};

enum class RDomStrategy {
    RegisterAccum = 0,
    RFactorParallel = 1,
    AtomicParallel = 2,
};

struct CPUCandidateConfig {
    DominanceLatticeLevel lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
    bool allow_inline = true;
    int vec_width_mult = 1;  // Multiplier k in k * natural_vector_size(T_stage)
    int tile_x = 0;          // 0 = 1D scanline; >0 = outer X-tile synthesized from F_outer(x)
    int tile_y = 32;         // Outer Y-strip/tile synthesized from F_outer(y)
    int unroll_x = 1;        // Bounded by Live-SSA / accumulator register cap
    int unroll_y = 1;        // Bounded by Live-SSA / accumulator register cap
    int unroll_c = 1;        // Third-axis register accumulator tile factor
    int rvar_chunk = 0;      // >0 splits dominant RVar into (ro, ri, rvar_chunk) for tile staging
    bool inner_permute_non_stride1 = false;
    bool transpose_tile_l1 = false;
    bool fuse_outer_parallel = true;
    bool enable_explicit_fold = false;
    bool enable_async_ring = false;
    bool enable_prefetch = false;
    bool prefer_reuse_axis = false;
    bool enable_compute_with = false;
    bool self_wrap_scatter = false;
    RDomStrategy rdom_strategy = RDomStrategy::RegisterAccum;
    int rfactor_split = 4;
};

struct GPUCandidateConfig {
    int bx = 16;
    int by = 16;
    int coarsen_x = 1;
    int coarsen_y = 1;
    int rvar_chunk = 0;
    bool stage_rvar_in_shared = false;
    bool use_async_shared_copy = false;
    bool prefer_reuse_axis = false;
    bool use_gpu_lanes = false;
    bool enable_compute_with = false;
    bool self_wrap_scatter = false;
    DominanceLatticeLevel lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
    bool allow_inline = true;
    RDomStrategy rdom_strategy = RDomStrategy::RegisterAccum;
    int rfactor_split = 8;
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_CANDIDATE_CONFIG_H
