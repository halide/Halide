#ifndef HALIDE_PROFILE_GUIDED_ESTIMATES_COST_ALGEBRA_H
#define HALIDE_PROFILE_GUIDED_ESTIMATES_COST_ALGEBRA_H

// Single-source physical work, memory-tier traffic, and Roofline latency algebra (`StageCostTerms`)
// shared across `Fusion`, `Recompute`, `Roofline`, `Estimates`, `Simulation`, and `SurrogateModel`.
// Inline pure physics equations depend only on `hardware/Model.h` + `analysis/Analyzer.h` so both
// `pgas_worker_core` and `pgas_core` evaluate identical cost formulas without link cycles.

#include "Config.h"
#include "analysis/Analyzer.h"
#include "hardware/Model.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct SubgraphFootprintPlan;
struct ScheduleTree;
struct TraceReport;

// Canonical 6-feature physical work/traffic vector + decomposed Roofline latency terms.
// Its 6 physical components map 1-for-1 onto `SurrogateModel::FeatureVec` (`kNumFeatures = 6`),
// guaranteeing `SurrogateModel(x, beta_0) == TieredRoofline(x)` at zero hardware observations.
struct StageCostTerms {
    // 6 physical work & traffic features (non-negative, additive across stages in a group):
    double effective_alu_ops = 0.0;      // [0] Vector/lane-scaled ALU ops (+ inlined load ops on ComputeInline)
    double l1_or_shared_bytes = 0.0;     // [1] L1D / CPUStack / GPUShared / GPUSharedAsync bytes
    double l2_bytes = 0.0;               // [2] L2 tile / ring-buffer bytes
    double dram_bytes = 0.0;             // [3] DRAM / SLC round-trip, reload, and host<->device bytes
    double sync_and_alloc_events = 0.0;  // [4] Parallel task dispatches, kernel launches, barriers, heap allocs
    double scalar_and_gather_ops = 0.0;  // [5] Scalarized loads/stores + weighted non-coalesced gathers/scatters

    // Decomposed latency lower-bound terms (ns), preserving exact separation between realized compute,
    // inlined recompute (ALU + loads at stencil rate), DRAM bandwidth, allocation, and sync/imbalance:
    double peak_compute_ns = 0.0;
    double inlined_recompute_ns = 0.0;
    double dram_transfer_ns = 0.0;
    double alloc_ns = 0.0;
    double launch_and_imbalance_ns = 0.0;
    double compile_penalty_ns = 0.0;

    double compute_side_ns() const {
        return peak_compute_ns + inlined_recompute_ns;
    }

    double roofline_ns() const {
        return (std::max)(compute_side_ns(), dram_transfer_ns) + alloc_ns + launch_and_imbalance_ns;
    }

    double objective_ns() const {
        return roofline_ns() + compile_penalty_ns;
    }

    std::array<double, 6> to_surrogate_features() const {
        return {effective_alu_ops,
                l1_or_shared_bytes,
                l2_bytes,
                dram_bytes,
                sync_and_alloc_events,
                scalar_and_gather_ops};
    }

    StageCostTerms &operator+=(const StageCostTerms &o) {
        effective_alu_ops += o.effective_alu_ops;
        l1_or_shared_bytes += o.l1_or_shared_bytes;
        l2_bytes += o.l2_bytes;
        dram_bytes += o.dram_bytes;
        sync_and_alloc_events += o.sync_and_alloc_events;
        scalar_and_gather_ops += o.scalar_and_gather_ops;
        peak_compute_ns += o.peak_compute_ns;
        inlined_recompute_ns += o.inlined_recompute_ns;
        dram_transfer_ns += o.dram_transfer_ns;
        alloc_ns += o.alloc_ns;
        launch_and_imbalance_ns += o.launch_and_imbalance_ns;
        compile_penalty_ns += o.compile_penalty_ns;
        return *this;
    }
};

// Pure inline cost of materializing a root intermediate buffer of `bytes` (write + read round-trip,
// per-byte allocation overhead, and one launch/barrier when `include_launch_or_barrier` is true).
inline double evaluate_root_roundtrip_overhead_ns(const CostModelParams &costs,
                                                  double bytes,
                                                  double effective_roundtrip_bw_bytes_per_ns,
                                                  bool include_launch_or_barrier = true) {
    const double clamped_bytes = (std::max)(0.0, bytes);
    const double bw = (std::max)(1e-6, effective_roundtrip_bw_bytes_per_ns);
    const double mem_ns = (2.0 * clamped_bytes) / bw;
    const double alloc_ns = clamped_bytes * (std::max)(0.0, costs.alloc_ns_per_byte);
    const double sync_ns = include_launch_or_barrier ? (std::max)(0.0, costs.launch_or_barrier_ns) : 0.0;
    return mem_ns + alloc_ns + sync_ns;
}

// Pure inline comparison used by `Recompute.cpp`: compares total inlined re-evaluation latency
// (`inline_evals * ops_per_point / effective_ops_per_ns`) against computing once at root plus
// round-trip memory, allocation, and launch overhead.
struct InlineVsMaterializeComparison {
    double recompute_ns = 0.0;
    double materialize_ns = 0.0;

    bool prefer_inline() const {
        return recompute_ns <= materialize_ns;
    }
};

inline InlineVsMaterializeComparison compare_inline_vs_materialize_ns(
    double inline_evals,
    double root_points,
    double ops_per_point_with_loads,
    double root_bytes,
    double effective_ops_per_ns,
    double effective_roundtrip_bw_bytes_per_ns,
    double alloc_ns_per_byte,
    double launch_ns) {
    const double rate = (std::max)(1e-6, effective_ops_per_ns);
    const double bw = (std::max)(1e-6, effective_roundtrip_bw_bytes_per_ns);
    InlineVsMaterializeComparison cmp;
    cmp.recompute_ns = ((std::max)(0.0, inline_evals) * (std::max)(0.0, ops_per_point_with_loads)) / rate;
    cmp.materialize_ns =
        ((std::max)(0.0, root_points) * (std::max)(0.0, ops_per_point_with_loads)) / rate +
        (std::max)(0.0, launch_ns) +
        (std::max)(0.0, root_bytes) * (std::max)(0.0, alloc_ns_per_byte) +
        (2.0 * (std::max)(0.0, root_bytes)) / bw;
    return cmp;
}

// Pure inline Roofline prior reciprocal-throughput vector `beta_0` (`ns` per unit of each of the
// 6 `StageCostTerms` features), shared with `SurrogateModel::compute_roofline_prior`.
inline std::array<double, 6> derive_roofline_prior_weights(const HardwareModel &hw_model) {
    const CostModelParams &c = hw_model.costs;
    const double inv_alu = 1.0 / (std::max)(1e-3, c.peak_compute_ops_per_ns);
    const double inv_l1 = 1.0 / (std::max)(1e-3, c.l1_bw_bytes_per_ns);
    const double inv_l2 = 1.0 / (std::max)(1e-3, c.l2_bw_bytes_per_ns);
    const double inv_dram = 1.0 / (std::max)(1e-3, c.structural_dram_bw_bytes_per_ns);
    const double task_ns = (std::max)(1.0, hw_model.caps.is_gpu ?
                                               c.launch_or_barrier_ns :
                                               c.per_task_dispatch_ns);
    const double gather_ns = inv_l1 * 4.0 * (std::max)(1.0, c.gather_cache_miss_multiplier);
    return {inv_alu, inv_l1, inv_l2, inv_dram, task_ns, gather_ns};
}

struct SubgraphCostBreakdown {
    std::vector<StageCostTerms> per_func;  // Indexed by `sg.func_indices` position
    StageCostTerms total;
    double roofline_ns = 0.0;
};

// Evaluates per-Func and aggregate `StageCostTerms` across `sg` from `plan` and `hw_model`,
// optionally stamping `est_roofline_ns` onto `candidate` when `annotate_candidate` is true.
SubgraphCostBreakdown evaluate_subgraph_cost_breakdown(
    ScheduleTree &candidate,
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    const Subgraph &sg,
    const SubgraphFootprintPlan &plan,
    const HardwareModel &hw_model,
    const PrunerConfig &ptune,
    bool annotate_candidate = true);

// Read-only overload leaving `candidate` unmutated.
SubgraphCostBreakdown evaluate_subgraph_cost_breakdown_readonly(
    const ScheduleTree &candidate,
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    const Subgraph &sg,
    const SubgraphFootprintPlan &plan,
    const HardwareModel &hw_model,
    const PrunerConfig &ptune);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ESTIMATES_COST_ALGEBRA_H
