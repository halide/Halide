#ifndef HALIDE_PROFILE_GUIDED_PRUNER_CAPACITY_H
#define HALIDE_PROFILE_GUIDED_PRUNER_CAPACITY_H

// Analytical capacity rules (Equations 1-4): L1D/GPUShared working-set cap, cluster L2 and
// memory-limit cap, span-aware TLB page guard with in-place repair, and register unroll cap.

#include "hardware/Model.h"
#include "pruner/Footprint.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Context passed to each `ConstraintRule` in `ConstraintRuleRegistry`.
struct ConstraintContext {
    ScheduleTree &candidate;
    const FuncGraphInfo &dag;
    const Subgraph &sg;
    const SubgraphFootprintPlan &plan;
    const HardwareModel &hw_model;
    bool is_gpu = false;
    uint64_t memory_limit_bytes = 0;
    const TuningConfig &tuning;
};

// Pluggable analytical capacity/legality rule evaluated over `MemoryHierarchy` & `HardwareModel`.
class ConstraintRule {
public:
    virtual ~ConstraintRule() = default;
    virtual std::string_view name() const = 0;
    virtual bool is_hard() const = 0;
    virtual bool check(ConstraintContext &ctx, Rejection *rejection) const = 0;
};

class ConstraintRuleRegistry {
public:
    void register_rule(std::unique_ptr<ConstraintRule> rule);
    const std::vector<std::unique_ptr<ConstraintRule>> &rules() const {
        return rules_;
    }

    // Default ordered rules over `MemoryHierarchy`: L1D/GPUShared, L2/MemoryLimit, RegisterUnroll.
    static const ConstraintRuleRegistry &default_rules();

private:
    std::vector<std::unique_ptr<ConstraintRule>> rules_;
};

// Appends hardware-level stage diagnostic notes (narrow SIMD width, partial warp threadgroups,
// under-parallelized CPU root tasks) for `Explainer` from `HardwareModel` capabilities.
void diagnose_stage_hardware_checks(const FuncNode &node,
                                    const FuncScheduleSpec &spec,
                                    size_t stage_pos,
                                    bool at_root,
                                    const HardwareModel &hw_model,
                                    std::vector<std::string> &checks_out);

// Equation 1: L1D (CPU) / Shared-Memory & Threadgroup (GPU) Inner Working-Set Cap.
bool evaluate_l1_and_gpu_shared(ScheduleTree &candidate,
                                const FuncGraphInfo &dag,
                                const Subgraph &sg,
                                const SubgraphFootprintPlan &plan,
                                const HardwareProfile &hw,
                                bool is_gpu,
                                Rejection *rejection,
                                const TuningConfig &tuning);

// Estimates the product of outer parallel (CPU) or `GPUBlock` (GPU) loop trip counts on
// stage 0 of `node`. Pure function.
uint64_t estimate_parallel_trips(const FuncNode &node,
                                 const FuncScheduleSpec &spec,
                                 uint64_t tx,
                                 uint64_t ty,
                                 bool is_gpu);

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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PRUNER_CAPACITY_H
