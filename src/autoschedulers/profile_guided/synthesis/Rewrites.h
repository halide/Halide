#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_REWRITES_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_REWRITES_H

// Level-A verified, lock-respecting (`ScheduleLock`) primitive rewrite operators on `ScheduleTree`.

#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "schedule/Schedule.h"
#include "synthesis/Legality.h"

#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// 1. Inlines pure single-stage `func_idx` into all consumers when unlocked and unanchored.
bool inline_func(ScheduleTree &tree, const FuncGraphInfo &dag, int func_idx);

// 2. Materializes `func_idx` at `ComputeRoot` with a safe hardware-bound loop schedule.
bool materialize_root(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      const TraceReport *trace,
                      const Target &target,
                      const HardwareProfile &hw,
                      const GrammarConfig &gtune,
                      int func_idx);

// 3. Attaches `func_idx` via `ComputeAt(host_func, at_var)` in `mem_type` with optional hoisting.
bool attach_compute_at(ScheduleTree &tree,
                       const FuncGraphInfo &dag,
                       int func_idx,
                       const std::string &host_func,
                       const std::string &at_var,
                       MemoryType mem_type = MemoryType::Auto,
                       bool hoist_storage = false);

// 4. Attaches `func_idx` as a folded sliding-window ring `StoreAt(host_func, store_var)` +
//    `ComputeAt(host_func, compute_var)` + `fold_storage(fold_dim, fold_factor)`.
bool attach_sliding_ring(ScheduleTree &tree,
                         const FuncGraphInfo &dag,
                         int func_idx,
                         const std::string &host_func,
                         const std::string &store_var,
                         const std::string &compute_var,
                         const std::string &fold_dim,
                         int fold_factor);

// 5. Splits a subset of `func_idx`'s consumers into an independent `clone_in` (`SplitCone`) node.
bool split_clone_cone(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      int func_idx,
                      const std::vector<std::string> &consumers,
                      const std::string &anchor_func,
                      const std::string &compute_var,
                      const std::string &store_var,
                      MemoryType mem_type,
                      int vec_lanes,
                      bool hoist_storage);

// 6. Attaches a `WrapEdge` (`.in()` / `.in().in()`) staging node onto `func_idx`.
bool wrap_stage_edge(ScheduleTree &tree,
                     const FuncGraphInfo &dag,
                     int func_idx,
                     StagingSpec wrap_spec);

// 7. Wraps a root scatter/reduction `func_idx` in `SelfWrapRoot` (`f.in()` outer wrapper).
bool self_wrap_scatter(ScheduleTree &tree,
                       const FuncGraphInfo &dag,
                       int func_idx,
                       const std::string &outer_var,
                       MemoryType mem_type,
                       int vec_lanes);

// 8. Enables associative `.rfactor(rvar, u)` decomposition on `stage_idx` of `func_idx`.
bool factor_reduction(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      int func_idx,
                      int stage_idx,
                      const std::string &rvar_name,
                      int factor,
                      bool vectorize_intermediate = true);

// 9. Replaces `stage_plan.stage_index` on `func_idx` with a complete loop tile/order plan.
bool tile_and_order_stage(ScheduleTree &tree,
                          const FuncGraphInfo &dag,
                          int func_idx,
                          StageScheduleSpec stage_plan);

// 10. Binds loop execution annotations and target-specific directives onto `func_idx` / `stage_idx`.
bool bind_execution_unit(ScheduleTree &tree,
                         int func_idx,
                         int stage_idx,
                         const std::vector<LoopBinding> &bindings,
                         const std::vector<TargetDirective> &stage_directives = {},
                         const std::vector<TargetDirective> &func_directives = {},
                         MemoryType mem_override = MemoryType::Auto);

// 11. Permutes storage layout (`reorder_storage`) and applies or clears `align_storage`.
bool align_and_order_storage(ScheduleTree &tree,
                             int func_idx,
                             const std::vector<std::string> &storage_order,
                             const std::string &align_dim,
                             int align_modulus,
                             bool reset_storage_order = false,
                             bool clear_alignment = false);

// 12. Attaches conjunctive fast-path `.specialize()` parameter and dimension guards.
bool synthesize_guards(ScheduleTree &tree,
                       const FuncGraphInfo &dag,
                       const GrammarConfig &gtune);

// 13. Updates one stage split's integer factor (honoring `ScheduleLock::Stages`, `SplitFactors`,
//     and `Storage`), keeping `tile_x`/`tile_y` and `fold_storage` consistent.
bool update_stage_split_factor(ScheduleTree &tree,
                               int func_idx,
                               int stage_idx,
                               size_t split_idx,
                               int new_factor,
                               int FuncScheduleSpec::*tile_field = nullptr,
                               const std::string &fold_dim = {});

// 14. Sets `never_partition_all` on `func_idx` (honoring `ScheduleLock::Stages`).
bool set_func_never_partition(ScheduleTree &tree, int func_idx, bool value = true);

// 15. Appends a CPU `.prefetch(...)` directive on `stage_idx` (honoring `ScheduleLock::Stages`).
bool add_stage_prefetch(ScheduleTree &tree, int func_idx, int stage_idx, PrefetchSpec prefetch);

// 16. Hoists `func_idx` to `ComputeRoot` while keeping its existing stage loop nest intact
//     (used when upstream producers are still anchored to its stage loops).
bool hoist_to_root_preserving_stages(ScheduleTree &tree,
                                     const FuncGraphInfo &dag,
                                     int func_idx,
                                     bool parallelize_outermost = false);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_REWRITES_H
