#ifndef HALIDE_PROFILE_GUIDED_SEARCH_PRUNER_H
#define HALIDE_PROFILE_GUIDED_SEARCH_PRUNER_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// The pruning rule that rejected a candidate.
enum class RejectKind {
    None,
    InvalidSubgraph,  // Bad Func index or missing FuncScheduleSpec.
    IllegalInline,    // ComputeInline on an output, extern, or update Func.
    GpuThreads,       // Threads per threadgroup.
    GpuSharedMemory,  // Per-kernel GPUShared bytes.
    CpuL1Cap,         // Inner working set vs L1D.
    L2Cap,            // Per-thread tile/line buffers vs L2.
    MemoryLimit,      // Peak allocation vs memory_limit_bytes.
    TlbThrashing,     // Active pages vs TLB entries.
    RegisterUnroll,   // Unrolled live registers vs register file.
    RDomUnroll,       // RVar unroll product.
};

// Hard rejections (illegal schedules, GPU resource limits, and the memory limit) are never
// relaxed by the soft-bounded fallback; the others only exceed a cache or register budget.
bool is_hard_reject(RejectKind kind);

struct PruneDecision {
    bool feasible = true;
    bool repaired_tlb = false;
    double roofline_lower_bound_ns = 0.0;
    double onchip_traffic_ns = 0.0;
    RejectKind reject_kind = RejectKind::None;
    std::string reject_reason;
};

// Deterministic 64-bit hash of `cand` over `sg->func_indices` (or all `dag.nodes` when `sg` is
// null), mixing only topological Func indices, loop ordinals, and structural numeric/enum fields.
uint64_t compute_name_free_schedule_hash(const ScheduleTree &cand,
                                         const FuncGraphInfo &dag,
                                         const Subgraph *sg = nullptr);

struct SubgraphPruneStats {
    int unique_count = 0;
    int feasible_count = 0;
    bool soft_fallback_used = false;
    std::map<std::string, int> reject_histogram;
    std::vector<std::string> selected_archetypes;
};

// Evaluates the 5 physical pruning equations on `candidate` for `subgraph_id`,
// annotating estimated L1/L2/TLB/Roofline fields on each FuncScheduleSpec and
// optionally injecting strip/channel splits when TLB active pages exceed budget.
PruneDecision evaluate_and_prune_subgraph(ScheduleTree &candidate,
                                          const FuncGraphInfo &dag,
                                          const TraceReport &trace,
                                          int subgraph_id,
                                          const HardwareModel &hw_model,
                                          uint64_t memory_limit_bytes = 0,
                                          const TuningConfig &tuning = TuningConfig{});

PruneDecision evaluate_and_prune_subgraph(ScheduleTree &candidate,
                                          const FuncGraphInfo &dag,
                                          const TraceReport &trace,
                                          int subgraph_id,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          uint64_t memory_limit_bytes = 0,
                                          const TuningConfig &tuning = TuningConfig{});

// Prunes infeasible schedules, deduplicates by structural hash, sorts by Roofline
// lower-bound latency, and retains up to `keep_top_k` diverse candidates (always
// preserving at least one valid schedule via baseline fallback).
std::vector<ScheduleTree> filter_and_rank_candidates(std::vector<ScheduleTree> candidates,
                                                     const FuncGraphInfo &dag,
                                                     const TraceReport &trace,
                                                     int subgraph_id,
                                                     const Target &target,
                                                     const HardwareProfile &hw,
                                                     int keep_top_k,
                                                     uint64_t memory_limit_bytes = 0,
                                                     const TuningConfig &tuning = TuningConfig{},
                                                     SubgraphPruneStats *stats_out = nullptr);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_PRUNER_H
