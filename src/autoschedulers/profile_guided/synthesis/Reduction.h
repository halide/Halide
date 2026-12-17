#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_REDUCTION_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_REDUCTION_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/Dataflow.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"
#include "synthesis/Synthesis.h"

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Rule 3: Reduction (RDom) & Update Stage Decomposition (pure updates, sequential
// recurrences, histogram/scatter rfactor & atomic schedules, 2D/3D register-blocked
// accumulators, and RVar outer staging scopes). Called by `apply_stage_schedules` after
// Stage 0 tiling.
void apply_rdom_decomposition(FuncScheduleSpec &spec,
                              const FuncNode &node,
                              const TraceReport *trace,
                              const Target &target,
                              const HardwareModel &hw_model,
                              const CPUCandidateConfig &cpu_cfg,
                              const GPUCandidateConfig &gpu_cfg,
                              const GrammarConfig &gtune = GrammarConfig{},
                              const std::vector<int64_t> *compute_box_extents = nullptr);

void apply_rdom_decomposition(FuncScheduleSpec &spec,
                              const FuncNode &node,
                              const TraceReport *trace,
                              const Target &target,
                              const HardwareProfile &hw,
                              const CPUCandidateConfig &cpu_cfg,
                              const GPUCandidateConfig &gpu_cfg,
                              const GrammarConfig &gtune = GrammarConfig{},
                              const std::vector<int64_t> *compute_box_extents = nullptr);

// Parallelism-deficit .rfactor() split synthesis from RVar divisors & missing parallel work.
std::vector<int> synthesize_rfactor_splits(int64_t rvar_extent,
                                           int64_t pure_parallelism,
                                           int64_t target_parallelism,
                                           int natural_v);

// Internal helpers shared between `ReductionCPU.cpp` and `ReductionGPU.cpp`.
int64_t compute_rdom_total_extent(const StageDimsInfo &dims);
int64_t effective_rvar_stage_alu_ops(const StageAnalysis *sa);
size_t select_dominant_rvar_index(const StageDimsInfo &dims, bool commutative);
int compute_rfactor_chunk(int64_t rvar_extent,
                          int requested_slices,
                          int min_chunk = 2,
                          int max_slices = 32);
bool should_expose_outer_rvar_staging(const StageAnalysis *sa,
                                      const StageDimsInfo &dims,
                                      int explicit_chunk,
                                      bool force_stage_flag = false);
bool try_unroll_constant_rvar(StageScheduleSpec &st,
                              const DimBound &rv,
                              int max_rv_ext,
                              int64_t stage_alu_ops,
                              const GrammarConfig &gtune,
                              int &unrolled_prod,
                              std::vector<std::string> &out_loops,
                              std::set<std::string> &used_vars);

// Stage `RVar` loops after `partition_stage_rvars_for_staging`: `inner` run inside the GPU thread /
// CPU micro-tile and `outer` outside it (for producer tile staging), each innermost first.
struct RVarPartition {
    std::vector<std::string> inner;
    std::vector<std::string> outer;
};

RVarPartition partition_stage_rvars_for_staging(StageScheduleSpec &st,
                                                const StageDimsInfo &dims,
                                                bool expose_outer_rvar,
                                                int chunk,
                                                bool unroll_small_inner,
                                                const GrammarConfig &gtune,
                                                std::set<std::string> &used_vars,
                                                bool is_gpu = false);

void apply_cpu_update_stage(StageScheduleSpec &st,
                            FuncScheduleSpec &spec,
                            const FuncNode &node,
                            int stage_index,
                            const StageDimsInfo &dims,
                            const StageAnalysis *sa,
                            const AssocCheckInfo &assoc,
                            bool is_seq_recurrence,
                            bool is_scatter,
                            const CPUCandidateConfig &cpu_cfg,
                            const Target &target,
                            const HardwareModel &hw_model,
                            const GrammarConfig &gtune,
                            int natural_v,
                            int eff_threads,
                            std::set<std::string> &used_vars);

void apply_gpu_update_stage(StageScheduleSpec &st,
                            FuncScheduleSpec &spec,
                            const FuncNode &node,
                            const StageDimsInfo &dims,
                            const std::vector<int64_t> *compute_box_extents,
                            const StageAnalysis *sa,
                            const AssocCheckInfo &assoc,
                            bool is_seq_recurrence,
                            bool is_scatter,
                            const HardwareModel &hw_model,
                            const GPUCandidateConfig &gpu_cfg,
                            const GrammarConfig &gtune,
                            std::set<std::string> &used_vars);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_REDUCTION_H
