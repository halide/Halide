#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATES_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATES_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

#include <cstdint>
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

// Grafts one ScheduleTree per subgraph into a single composite pipeline ScheduleTree.
ScheduleTree graft_subgraph_schedules(const FuncGraphInfo &dag,
                                      const std::vector<ScheduleTree> &per_subgraph_trees);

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

// Parallelism-deficit .rfactor() split synthesis from RVar divisors & missing parallel work.
std::vector<int> synthesize_rfactor_splits(int64_t rvar_extent,
                                           int64_t pure_parallelism,
                                           int64_t target_parallelism,
                                           int natural_v);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_CANDIDATES_H
