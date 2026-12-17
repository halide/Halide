#ifndef HALIDE_PROFILE_GUIDED_SEARCH_CAPACITY_H
#define HALIDE_PROFILE_GUIDED_SEARCH_CAPACITY_H

// Analytical capacity rules (Equations 1-4): pure read-only checking (`check_subgraph_capacities`),
// metric annotation (`annotate_subgraph_capacity_metrics`), and isolated TLB page repair
// (`try_repair_subgraph_tlb_pages`).

#include "estimates/Footprint.h"
#include "hardware/Model.h"
#include "schedule/RealizationTree.h"
#include "search/Pruner.h"

#include <cstdint>
#include <optional>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Structured capacity violation returned by read-only checking or failed TLB repair.
struct CapacityViolation {
    RejectKind kind = RejectKind::None;
    FuncId func_idx = kInvalidFuncId;
    uint64_t observed = 0;
    uint64_t budget = 0;
    std::string reason;
};

// Pure read-only capacity check across Equations 1-4 (L1D / GPUShared & threadgroup bounds,
// cluster L2 & peak `memory_limit_bytes`, active TLB pages, and vector/thread register & RDom
// unroll bounds). Never mutates `candidate`; returns `std::nullopt` when all budgets hold.
std::optional<CapacityViolation> check_subgraph_capacities(
    const ScheduleTree &candidate,
    const FuncGraphInfo &dag,
    const Subgraph &sg,
    const SubgraphFootprintPlan &plan,
    const HardwareModel &hw_model,
    uint64_t memory_limit_bytes = 0,
    const TuningConfig &tuning = TuningConfig{});

// Stamps diagnostic `est_l1_bytes`, `est_l2_bytes`, and `est_tlb_pages` annotations onto each
// `FuncScheduleSpec` in `sg` from `plan` and `hw_model` without altering structural fields.
void annotate_subgraph_capacity_metrics(ScheduleTree &candidate,
                                        const FuncGraphInfo &dag,
                                        const Subgraph &sg,
                                        const SubgraphFootprintPlan &plan,
                                        const HardwareModel &hw_model,
                                        const TuningConfig &tuning = TuningConfig{});

// Demotes nested CPU `MemoryType::Stack` allocations exceeding the per-thread stack cap to
// hoisted `MemoryType::Auto` storage on accepted schedules.
void demote_oversized_stack_allocations(ScheduleTree &candidate,
                                        const FuncGraphInfo &dag,
                                        const Subgraph &sg,
                                        const SubgraphFootprintPlan &plan,
                                        const HardwareModel &hw_model,
                                        const TuningConfig &tuning = TuningConfig{});

// Attempts in-place Y-halving, planar channel hoisting, and X-strip splitting on CPU
// `ComputeRoot` stages in `sg` exceeding `ptune.tlb_utilization_cap * tlb_entries`, updating
// `plan` and setting `*repaired_tlb` when mutated. Returns a `CapacityViolation` if any stage
// still exceeds the TLB budget after repair.
std::optional<CapacityViolation> try_repair_subgraph_tlb_pages(
    ScheduleTree &candidate,
    const FuncGraphInfo &dag,
    const Subgraph &sg,
    SubgraphFootprintPlan &plan,
    const TraceReport &trace,
    const HardwareModel &hw_model,
    bool *repaired_tlb,
    const PrunerConfig &ptune = PrunerConfig{});

// Returns true on CPU targets when `scratch_bytes` exceeds the per-thread OS fast-heap
// threshold (`MemoryTierId::ThreadFastHeap`, defaulting to 16 KB).
bool exceeds_thread_fast_heap(uint64_t scratch_bytes, const HardwareModel &hw_model);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_CAPACITY_H
