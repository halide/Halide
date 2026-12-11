#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATES_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATES_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

#include <cstdint>
#include <unordered_set>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Builds a safe, hardware-vectorized/parallelized compute_root baseline schedule
// for the entire pipeline (preserving any locked entries in `locked_seed` when provided).
ScheduleTree generate_baseline_schedule(const FuncGraphInfo &dag,
                                        const Target &target,
                                        const HardwareProfile &hw,
                                        const TuningConfig &tuning = TuningConfig{},
                                        const ScheduleTree *locked_seed = nullptr);

// Enumerates deduplicated candidate ScheduleTrees for a single subgraph using the
// Algebraic Spanning Grammar, respecting any `ScheduleLock` masks on `locked_seed`.
std::vector<ScheduleTree> enumerate_subgraph_candidates(const FuncGraphInfo &dag,
                                                        const TraceReport &trace,
                                                        int subgraph_id,
                                                        const Target &target,
                                                        const HardwareProfile &hw,
                                                        int max_candidates,
                                                        uint64_t seed,
                                                        const TuningConfig &tuning = TuningConfig{},
                                                        const ScheduleTree *locked_seed = nullptr,
                                                        const ScheduleTree *precomputed_baseline = nullptr);

// Internal candidate-enumeration helpers shared across `Candidates.cpp`, `CandidatesCPU.cpp`,
// and `CandidatesGPU.cpp`.
struct SubgraphCharacteristics {
    bool has_stencil_edges = false;
    bool has_reductions = false;
    bool has_associative_rdom = false;
    bool has_rvar_bound_producer = false;
    bool has_scatter = false;
    bool has_multi_pure_dims = false;
    bool has_transposed_access = false;
    bool has_reuse_axis = false;
    bool has_external_producers = false;
    bool has_sibling_candidates = false;
    int rep_func_idx = 0;
    int64_t rep_ext_x = 256;
    int64_t rep_ext_y = 256;
    int lcm_qx = 1;
    int lcm_qy = 1;
    int active_buffers = 2;
    int64_t max_assoc_rvar_ext = 1;
    int64_t min_assoc_pure_par = 1;
};

struct CandidateBuckets {
    std::vector<ScheduleTree> tier1;
    std::vector<ScheduleTree> tier2;
    std::unordered_set<uint64_t> seen_hashes;
};

void emit_unique_candidate(ScheduleTree &cand,
                           bool high_priority,
                           const FuncGraphInfo &dag,
                           const TraceReport *trace_ptr,
                           const Target &target,
                           const HardwareProfile &hw,
                           const GrammarConfig &gtune,
                           CandidateBuckets &buckets);

void enumerate_cpu_subgraph_candidates(const FuncGraphInfo &dag,
                                       const TraceReport *trace_ptr,
                                       const Subgraph &sg,
                                       const SubgraphCharacteristics &ch,
                                       const ScheduleTree &baseline,
                                       const Target &target,
                                       const HardwareModel &hw_model,
                                       const GrammarConfig &gtune,
                                       CandidateBuckets &buckets);

void enumerate_gpu_subgraph_candidates(const FuncGraphInfo &dag,
                                       const TraceReport *trace_ptr,
                                       const Subgraph &sg,
                                       const SubgraphCharacteristics &ch,
                                       const ScheduleTree &baseline,
                                       const Target &target,
                                       const HardwareModel &hw_model,
                                       const GrammarConfig &gtune,
                                       CandidateBuckets &buckets);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATES_H
