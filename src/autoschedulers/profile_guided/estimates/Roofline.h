#ifndef HALIDE_PROFILE_GUIDED_ESTIMATES_ROOFLINE_H
#define HALIDE_PROFILE_GUIDED_ESTIMATES_ROOFLINE_H

// Equation 5: Recompute- & Fanout-Aware Roofline Lower-Bound Latency Estimator.

#include "Config.h"
#include "estimates/Footprint.h"
#include "hardware/Model.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Evaluates Roofline latency (in ns) for `alu_ops` and `dram_bytes` plus `sync_ns`
// against `CostModelParams` (`sustained_alu_ops_per_ns` and `dram_bw_bytes_per_ns`).
double evaluate_roofline_work_ns(const CostModelParams &costs,
                                 int64_t alu_ops,
                                 int64_t dram_bytes,
                                 double sync_ns = 0.0);

// Annotates `est_roofline_ns` on each Func in `sg` and writes total subgraph Roofline
// lower-bound latency (`max(FLOPs / PeakFLOPs + T_inlined, DRAM / BW_DRAM) + T_imbalance`, where
// `T_inlined` is the time to recompute inlined Funcs, loads included) to `*roofline_ns_out`.
void evaluate_roofline_lower_bound(ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
                                   const TraceReport &trace,
                                   const Subgraph &sg,
                                   const SubgraphFootprintPlan &plan,
                                   const HardwareModel &hw_model,
                                   double *roofline_ns_out,
                                   const PrunerConfig &ptune = PrunerConfig{});

void evaluate_roofline_lower_bound(ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
                                   const TraceReport &trace,
                                   const Subgraph &sg,
                                   const SubgraphFootprintPlan &plan,
                                   const HardwareProfile &hw,
                                   bool is_gpu,
                                   double *roofline_ns_out,
                                   const CostModelParams &costs,
                                   const PrunerConfig &ptune);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ESTIMATES_ROOFLINE_H
