#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_TILING_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_TILING_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/Dataflow.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"
#include "synthesis/Synthesis.h"

#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Schedules every stage of `node`: canonical tiling of the pure Stage 0 (Rule 2: CPU cache-line
// SIMD, 1D strips, 2D L2 tiles, workload-aware channel ordering, and GPU block/thread/coarsening)
// followed by update-stage RDom decomposition (Rule 3, see `Reduction.h`). `compute_box_extents`
// optionally supplies the exact `Internal::box_required` extents of `node` per invocation at its
// enclosing `compute_at` site.
void apply_stage_schedules(FuncScheduleSpec &spec,
                           const FuncNode &node,
                           const TraceReport *trace,
                           const Target &target,
                           const HardwareModel &hw_model,
                           const CPUCandidateConfig &cpu_cfg,
                           const GPUCandidateConfig &gpu_cfg,
                           const GrammarConfig &gtune = GrammarConfig{},
                           const std::vector<int64_t> *compute_box_extents = nullptr);

void apply_stage_schedules(FuncScheduleSpec &spec,
                           const FuncNode &node,
                           const TraceReport *trace,
                           const Target &target,
                           const HardwareProfile &hw,
                           const CPUCandidateConfig &cpu_cfg,
                           const GPUCandidateConfig &gpu_cfg,
                           const GrammarConfig &gtune = GrammarConfig{},
                           const std::vector<int64_t> *compute_box_extents = nullptr);

// Shared pure-dimension alignment, sliver-absorption, static-bounds, register-budget, and
// workgroup-clamping helpers used across `TilingCPU`, `TilingGPU`, `Reduction`, and `TensorTiler`.
int align_up_quantum(int val, int quantum);
int absorb_halo_sliver_tile(int tile, int64_t extent, bool is_output, bool require_two_tiles = false);
int64_t resolve_tiled_dim_extent(const StageDimsInfo &dims,
                                 size_t dim_idx,
                                 const std::vector<int64_t> *compute_box_extents);
bool has_all_static_bounds(const FuncNode &node);
int stage_register_accumulator_cap(const HardwareModel &hw_model,
                                   const GrammarConfig &gtune,
                                   double reg_utilization_cap = -1.0,
                                   int max_gpu_regs = 64,
                                   int min_acc = 2,
                                   int max_acc = 24);
int effective_workgroup_thread_cap(const HardwareModel &hw_model, const GrammarConfig &gtune);
std::pair<int, int> clamp_2d_workgroup_shape(int req_bx,
                                             int req_by,
                                             int max_threads,
                                             int min_by = 2);

// Tail strategy for splitting a loop by `factor`: `ShiftInwards` for a pure CPU stage whose safe
// extent holds at least two full blocks (and not a parallel outer loop under a sanitizer),
// otherwise `GuardWithIf`.
TailStrategy select_tail_strategy(int stage_index,
                                  bool is_rvar,
                                  int64_t safe_extent,
                                  int factor,
                                  const Target &target,
                                  bool outer_is_parallel);

// Inner vector/cache-line split synthesis: {k * V} U {cache_line_bytes / sizeof(T)} U exact divisors.
std::vector<int> synthesize_inner_vector_factors(int64_t extent,
                                                 int elem_bytes,
                                                 int natural_v,
                                                 int cache_line_bytes,
                                                 int max_vec_mult);

// Outer tile/strip split synthesis from hardware cache/page/thread boundaries, IR divisors,
// bracketing powers of two, and rational Jacobian denominator q-alignment.
std::vector<int> synthesize_outer_tile_factors(int64_t extent,
                                               int align_quantum,
                                               int64_t row_stride_bytes,
                                               int active_buffers,
                                               const HardwareProfile &hw,
                                               const GrammarConfig &gtune);

// Internal CPU pure-stage tiling dispatcher (implemented in `synthesis/TilingCPU.cpp`).
void apply_cpu_canonical_tiling(FuncScheduleSpec &spec,
                                StageScheduleSpec &st,
                                const FuncNode &node,
                                const StageDimsInfo &dims,
                                const TraceReport *trace,
                                const Target &target,
                                const HardwareModel &hw_model,
                                const CPUCandidateConfig &cpu_cfg,
                                const GrammarConfig &gtune,
                                const std::vector<int64_t> *compute_box_extents,
                                std::set<std::string> &used_vars);

// Internal GPU pure-stage tiling dispatcher (implemented in `synthesis/TilingGPU.cpp`).
void apply_gpu_canonical_tiling(FuncScheduleSpec &spec,
                                StageScheduleSpec &st,
                                const FuncNode &node,
                                const StageDimsInfo &dims,
                                const HardwareModel &hw_model,
                                const GPUCandidateConfig &gpu_cfg,
                                const GrammarConfig &gtune,
                                const std::vector<int64_t> *compute_box_extents,
                                std::set<std::string> &used_vars);

// Re-tiles an attached CPU producer `spec` at `level` (optionally scoped to `compute_box`).
void retile_attached_func(FuncScheduleSpec &spec,
                          const FuncNode &node,
                          const TraceReport *trace,
                          const Target &target,
                          const HardwareProfile &hw,
                          const GrammarConfig &gtune,
                          FusionDepth level,
                          const std::vector<int64_t> *compute_box = nullptr);

// Re-tiles an attached `GPUShared` producer `spec` using cooperative thread dims matched to `host_spec`.
void retile_attached_gpu_shared_func(FuncScheduleSpec &spec,
                                     const FuncNode &node,
                                     const TraceReport *trace,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const TacticsConfig &ttune,
                                     const GrammarConfig &gtune,
                                     const std::vector<int64_t> &compute_box,
                                     const FuncScheduleSpec *host_spec = nullptr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_TILING_H
