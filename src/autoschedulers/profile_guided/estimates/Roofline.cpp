// Roofline lower-bound estimator (Equation 5): thin wrapper around `CostAlgebra`.

#include "estimates/Roofline.h"

#include "estimates/CostAlgebra.h"

#include <algorithm>
#include <cstdint>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

double evaluate_roofline_work_ns(const CostModelParams &costs,
                                 int64_t alu_ops,
                                 int64_t dram_bytes,
                                 double sync_ns) {
    const double compute_ns =
        static_cast<double>((std::max)(int64_t{0}, alu_ops)) /
        (std::max)(1e-6, costs.sustained_alu_ops_per_ns);
    const double mem_ns =
        static_cast<double>((std::max)(int64_t{0}, dram_bytes)) /
        (std::max)(1e-6, costs.dram_bw_bytes_per_ns);
    return (std::max)(compute_ns, mem_ns) + sync_ns;
}

void evaluate_roofline_lower_bound(ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
                                   const TraceReport &trace,
                                   const Subgraph &sg,
                                   const SubgraphFootprintPlan &plan,
                                   const HardwareModel &hw_model,
                                   double *roofline_ns_out,
                                   const PrunerConfig &ptune) {
    const SubgraphCostBreakdown breakdown =
        evaluate_subgraph_cost_breakdown(candidate, dag, trace, sg, plan, hw_model, ptune,
                                         /*annotate_candidate=*/true);
    if (roofline_ns_out != nullptr) {
        *roofline_ns_out = breakdown.roofline_ns;
    }
}

void evaluate_roofline_lower_bound(ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
                                   const TraceReport &trace,
                                   const Subgraph &sg,
                                   const SubgraphFootprintPlan &plan,
                                   const HardwareProfile &hw,
                                   bool is_gpu,
                                   double *roofline_ns_out,
                                   const CostModelParams &costs,
                                   const PrunerConfig &ptune) {
    TuningConfig tuning;
    tuning.pruner = ptune;
    Target synth_target(Target::OSUnknown, Target::ArchUnknown, 64);
    if (is_gpu) {
        synth_target.set_feature(Target::CUDA);
    }
    HardwareModel hm = HardwareModel::from_profile(synth_target, hw, tuning);
    hm.caps.is_gpu = is_gpu;
    hm.costs = costs;
    hm.costs.peak_compute_ops_per_ns =
        hw.memory_system.peak_fp32_gflops > 0.0 ?
            hw.memory_system.peak_fp32_gflops :
            costs.sustained_alu_ops_per_ns;
    hm.costs.structural_dram_bw_bytes_per_ns =
        hw.memory_system.sustained_dram_bw_gbps > 0.0 ?
            hw.memory_system.sustained_dram_bw_gbps :
            costs.dram_bw_bytes_per_ns;
    evaluate_roofline_lower_bound(candidate, dag, trace, sg, plan, hm, roofline_ns_out, ptune);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
