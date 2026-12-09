#include "Pruner.h"

#include "FuncQueries.h"
#include "PrunerInternal.h"

#include <cstddef>
#include <cstdint>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

// Checks that all subgraph Func indices are valid, present in `candidate`, and do not inline
// output, extern, or multi-stage update Funcs. Writes `*rejection` on failure.
bool validate_subgraph_specs(const ScheduleTree &candidate,
                             const FuncGraphInfo &dag,
                             const Subgraph &sg,
                             Rejection *rejection) {
    for (int f_idx : sg.func_indices) {
        if (f_idx < 0 || static_cast<size_t>(f_idx) >= dag.nodes.size()) {
            *rejection = {RejectKind::InvalidSubgraph, "Invalid Func index in subgraph"};
            return false;
        }
        const FuncNode &node = dag.nodes[f_idx];
        const FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            *rejection = {RejectKind::InvalidSubgraph, "Missing FuncScheduleSpec for '" + node.name + "'"};
            return false;
        }
        if (spec->placement == PlacementKind::ComputeInline &&
            (node.is_output || node.is_extern || node.stages.size() > 1)) {
            *rejection = {RejectKind::IllegalInline,
                          "Illegal ComputeInline on output, extern, or update Func '" + node.name + "'"};
            return false;
        }
    }
    return true;
}

}  // namespace

bool is_hard_reject(RejectKind kind) {
    switch (kind) {
    case RejectKind::IllegalInline:
    case RejectKind::GpuThreads:
    case RejectKind::GpuSharedMemory:
    case RejectKind::MemoryLimit:
        return true;
    default:
        return false;
    }
}

PruneDecision evaluate_and_prune_subgraph(ScheduleTree &candidate,
                                          const FuncGraphInfo &dag,
                                          const TraceReport &trace,
                                          int subgraph_id,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          uint64_t memory_limit_bytes,
                                          const TuningConfig &tuning) {
    PruneDecision decision;
    auto reject = [&](Rejection &&rejection) {
        decision.feasible = false;
        decision.reject_kind = rejection.kind;
        decision.reject_reason = std::move(rejection.reason);
        return decision;
    };
    Subgraph fallback_sg;
    const Subgraph *sg = resolve_subgraph(dag, subgraph_id, &fallback_sg);
    if (!sg || sg->func_indices.empty()) {
        return decision;
    }

    Rejection rejection;
    if (!validate_subgraph_specs(candidate, dag, *sg, &rejection)) {
        return reject(std::move(rejection));
    }

    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    const bool is_gpu = candidate_uses_gpu(candidate, *sg, dag, hw_model);
    SubgraphFootprintPlan plan = compute_subgraph_footprints(candidate, dag, trace, *sg, hw);
    const PrunerTuningConfig &ptune = tuning.pruner;
    const uint64_t page_sz = static_cast<uint64_t>(
        hw.cache_hierarchy.page_size_bytes > 0 ? hw.cache_hierarchy.page_size_bytes : kDefaultPageSizeBytes);

    // Pre-populate L1, L2, TLB, and Roofline annotations so rejected candidates still carry
    // complete diagnostic metrics for soft-bound fallback ranking.
    Rejection r1_rejection;
    Rejection r2_rejection;
    const bool r1_ok = evaluate_l1_and_gpu_shared(
        candidate, dag, *sg, plan, hw, is_gpu, &r1_rejection, tuning);
    const bool r2_ok = evaluate_l2_and_memory_limit(
        candidate, dag, *sg, plan, hw, is_gpu, memory_limit_bytes, &r2_rejection, tuning);
    annotate_subgraph_tlb_pages(candidate, dag, *sg, plan, page_sz);
    evaluate_roofline_lower_bound(
        candidate, dag, trace, *sg, plan, hw, is_gpu, &decision.roofline_lower_bound_ns, hw_model.costs, ptune);

    if (!r1_ok) {
        return reject(std::move(r1_rejection));
    }
    if (!r2_ok) {
        return reject(std::move(r2_rejection));
    }

    if (!evaluate_and_repair_tlb_pages(candidate, dag, *sg, plan, trace, hw, is_gpu,
                                       &decision.repaired_tlb, &rejection, ptune)) {
        return reject(std::move(rejection));
    }

    if (decision.repaired_tlb) {
        if (!evaluate_l1_and_gpu_shared(candidate, dag, *sg, plan, hw, is_gpu, &rejection, tuning) ||
            !evaluate_l2_and_memory_limit(candidate, dag, *sg, plan, hw, is_gpu,
                                          memory_limit_bytes, &rejection, tuning)) {
            return reject(std::move(rejection));
        }
    }

    if (!evaluate_register_unroll_cap(candidate, dag, *sg, hw, is_gpu, &rejection, tuning)) {
        return reject(std::move(rejection));
    }

    if (decision.repaired_tlb) {
        evaluate_roofline_lower_bound(
            candidate, dag, trace, *sg, plan, hw, is_gpu, &decision.roofline_lower_bound_ns, hw_model.costs, ptune);
    }

    decision.feasible = true;
    return decision;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
