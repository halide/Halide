#ifndef HALIDE_PROFILE_GUIDED_SEARCH_CAPACITY_H
#define HALIDE_PROFILE_GUIDED_SEARCH_CAPACITY_H

// Analytical capacity rules (Equations 1-4): L1D/GPUShared working-set cap, cluster L2 and
// memory-limit cap, span-aware TLB page guard with in-place repair, and register unroll cap.

#include "estimates/Footprint.h"
#include "hardware/Model.h"
#include "search/Pruner.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Which rule rejected a candidate, and the human-readable reject message.
struct Rejection {
    RejectKind kind = RejectKind::None;
    std::string reason;
};

// Equation 1: L1D (CPU) / Shared-Memory & Threadgroup (GPU) Inner Working-Set Cap.
bool evaluate_l1_and_gpu_shared(ScheduleTree &candidate,
                                const FuncGraphInfo &dag,
                                const Subgraph &sg,
                                const SubgraphFootprintPlan &plan,
                                const HardwareProfile &hw,
                                bool is_gpu,
                                Rejection *rejection,
                                const TuningConfig &tuning);

// Equation 2: Cluster-Shared L2 Line/Tile-Buffer Cap & Peak Memory Limit.
// Annotates `est_l2_bytes` on `ComputeRoot` Funcs and rejects schedules exceeding per-thread
// shared-L2 capacity or `memory_limit_bytes` (when > 0).
bool evaluate_l2_and_memory_limit(ScheduleTree &candidate,
                                  const FuncGraphInfo &dag,
                                  const Subgraph &sg,
                                  const SubgraphFootprintPlan &plan,
                                  const HardwareProfile &hw,
                                  bool is_gpu,
                                  uint64_t memory_limit_bytes,
                                  Rejection *rejection,
                                  const TuningConfig &tuning);

// Annotates `est_tlb_pages` on every Func in `sg` from `plan`. Mutates `candidate` in place.
void annotate_subgraph_tlb_pages(ScheduleTree &candidate,
                                 const FuncGraphInfo &dag,
                                 const Subgraph &sg,
                                 const SubgraphFootprintPlan &plan,
                                 uint64_t page_size_bytes);

// Equation 3: Span-Aware TLB Page Thrashing Guard (with In-Place Strip/Channel Repair).
// Expects `est_tlb_pages` on `sg` annotated from `plan` and attempts Y-halving, channel hoisting,
// and X-strip splitting on CPU `ComputeRoot` stages exceeding `tlb_utilization_cap * tlb_entries`.
bool evaluate_and_repair_tlb_pages(ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
                                   const Subgraph &sg,
                                   SubgraphFootprintPlan &plan,
                                   const TraceReport &trace,
                                   const HardwareProfile &hw,
                                   bool is_gpu,
                                   bool *repaired_tlb,
                                   Rejection *rejection,
                                   const PrunerConfig &ptune);

// Equation 4: Vector / Thread Register Pressure Unroll Cap.
bool evaluate_register_unroll_cap(const ScheduleTree &candidate,
                                  const FuncGraphInfo &dag,
                                  const Subgraph &sg,
                                  const HardwareProfile &hw,
                                  bool is_gpu,
                                  Rejection *rejection,
                                  const TuningConfig &tuning);

// Returns true on CPU targets when `scratch_bytes` exceeds the per-thread OS fast-heap
// threshold (`MemoryTierId::ThreadFastHeap`, defaulting to 16 KB).
bool exceeds_thread_fast_heap(uint64_t scratch_bytes, const HardwareModel &hw_model);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_CAPACITY_H
