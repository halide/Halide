#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_STORAGE_G_P_U_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_STORAGE_G_P_U_H

// Stateless GPU shared-memory and two-level register staging helpers shared by tactics.

#include "Config.h"
#include "analysis/Analyzer.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "schedule/Schedule.h"
#include "synthesis/Synthesis.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

std::pair<int, int> extract_effective_gpu_threads(const FuncScheduleSpec &cspec,
                                                  const ScopeTilePlan &fallback_plan);

void adapt_gpu_shared_in_threads(const FuncNode &node,
                                 const Target &target,
                                 const HardwareProfile &hw,
                                 int64_t panel_ext0,
                                 int host_bx,
                                 int host_by,
                                 int &out_bx,
                                 int &out_by,
                                 int &out_vec);

void try_upgrade_to_gpu_shared_async(const FuncNode &node,
                                     const FuncNode &anchor_node,
                                     PlacementKind node_placement,
                                     const std::vector<int64_t> &box_extents,
                                     const Target &target,
                                     const ScopeTilePlan &plan,
                                     const GrammarConfig &gtune,
                                     StagingSpec &ss,
                                     bool allow_scalar_downgrade = true);

void compute_gpu_per_thread_consumer_box(const FuncNode &cnode,
                                         const FuncScheduleSpec &cspec,
                                         const std::vector<int64_t> &outer_box,
                                         const ScopeTilePlan &eff_plan,
                                         std::vector<int64_t> &c_tbox_out,
                                         std::vector<bool> &c_dim_const_out);

void try_attach_register_load_stage_in(const FuncGraphInfo &dag,
                                       const FuncNode &node,
                                       const FuncNode &cnode,
                                       const FuncScheduleSpec &cspec,
                                       const std::vector<int64_t> &c_outer_box,
                                       const ScopeTilePlan &plan,
                                       const GrammarConfig &gtune,
                                       StagingSpec &ss);

// Builds a `StagingKind::WrapEdge` staging spec for `pnode` anchored at `anchor_node.at_var`,
// configuring GPU cooperative load thread shapes, bank-conflict coprime alignment, and `cp.async`
// upgrades when `adapt_gpu_threads` is true.
StagingSpec synthesize_edge_staging_spec(const HardwareModel &hw_model,
                                         const Target &target,
                                         const TuningConfig &tuning,
                                         const FuncNode &pnode,
                                         PlacementKind prod_placement,
                                         const FuncNode &anchor_node,
                                         const FuncScheduleSpec &anchor_spec,
                                         std::vector<std::string> consumer_funcs,
                                         const std::string &at_var,
                                         const std::vector<int64_t> &pbox,
                                         uint64_t est_bytes,
                                         MemoryType mem_type,
                                         bool adapt_gpu_threads = true,
                                         int override_gpu_bx = 0,
                                         int override_gpu_by = 0);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_STORAGE_G_P_U_H
