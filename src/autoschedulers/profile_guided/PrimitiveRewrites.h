#ifndef HALIDE_PROFILE_GUIDED_PRIMITIVE_REWRITES_H
#define HALIDE_PROFILE_GUIDED_PRIMITIVE_REWRITES_H

// Level-A verified, lock-respecting (`ScheduleLock`) primitive rewrite operators on `ScheduleTree`.

#include "Analyzer.h"
#include "HardwareModel.h"
#include "Legality.h"
#include "ScheduleTree.h"
#include "TraceAnalyzer.h"

#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// 1. Inlines pure single-stage `func_idx` into all consumers when unlocked and unanchored.
bool prim_inline_func(ScheduleTree &tree, const FuncGraphInfo &dag, int func_idx);

// 2. Materializes `func_idx` at `ComputeRoot` with a safe hardware-bound loop schedule.
bool prim_materialize_root(ScheduleTree &tree,
                           const FuncGraphInfo &dag,
                           const TraceReport *trace,
                           const Target &target,
                           const HardwareProfile &hw,
                           const GrammarTuningConfig &gtune,
                           int func_idx);

// 3. Attaches `func_idx` via `ComputeAt(host_func, at_var)` in `mem_type` with optional hoisting.
bool prim_attach_compute_at(ScheduleTree &tree,
                            const FuncGraphInfo &dag,
                            int func_idx,
                            const std::string &host_func,
                            const std::string &at_var,
                            MemoryType mem_type = MemoryType::Auto,
                            bool hoist_storage = false);

// 4. Attaches `func_idx` as a folded sliding-window ring `StoreAt(host_func, store_var)` +
//    `ComputeAt(host_func, compute_var)` + `fold_storage(fold_dim, fold_factor)`.
bool prim_attach_sliding_ring(ScheduleTree &tree,
                              const FuncGraphInfo &dag,
                              int func_idx,
                              const std::string &host_func,
                              const std::string &store_var,
                              const std::string &compute_var,
                              const std::string &fold_dim,
                              int fold_factor);

// 5. Splits a subset of `func_idx`'s consumers into an independent `clone_in` (`SplitCone`) node.
bool prim_split_clone_cone(ScheduleTree &tree,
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
bool prim_wrap_stage_edge(ScheduleTree &tree,
                          const FuncGraphInfo &dag,
                          int func_idx,
                          VirtualStageSpec wrap_spec);

// 7. Wraps a root scatter/reduction `func_idx` in `SelfWrapRoot` (`f.in()` outer wrapper).
bool prim_self_wrap_scatter(ScheduleTree &tree,
                            const FuncGraphInfo &dag,
                            int func_idx,
                            const std::string &outer_var,
                            MemoryType mem_type,
                            int vec_lanes);

// 8. Enables associative `.rfactor(rvar, u)` decomposition on `stage_idx` of `func_idx`.
bool prim_factor_reduction(ScheduleTree &tree,
                           const FuncGraphInfo &dag,
                           int func_idx,
                           int stage_idx,
                           const std::string &rvar_name,
                           int factor,
                           bool vectorize_intermediate = true);

// 9. Replaces `stage_plan.stage_index` on `func_idx` with a complete loop tile/order plan.
bool prim_tile_and_order_stage(ScheduleTree &tree,
                               const FuncGraphInfo &dag,
                               int func_idx,
                               StageScheduleSpec stage_plan);

// 10. Binds loop execution annotations and target-specific directives onto `func_idx` / `stage_idx`.
bool prim_bind_execution_unit(ScheduleTree &tree,
                              int func_idx,
                              int stage_idx,
                              const std::vector<LoopBinding> &bindings,
                              const std::vector<TargetDirective> &stage_directives = {},
                              const std::vector<TargetDirective> &func_directives = {},
                              MemoryType mem_override = MemoryType::Auto);

// 11. Permutes storage layout (`reorder_storage`) and applies coprime `align_storage`.
bool prim_align_and_order_storage(ScheduleTree &tree,
                                  int func_idx,
                                  const std::vector<std::string> &storage_order,
                                  const std::string &align_dim,
                                  int align_modulus);

// 12. Attaches conjunctive fast-path `.specialize()` parameter and dimension guards.
bool prim_synthesize_guards(ScheduleTree &tree,
                            const FuncGraphInfo &dag,
                            const Target &target,
                            const HardwareProfile &hw,
                            const GrammarTuningConfig &gtune);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_PRIMITIVE_REWRITES_H
