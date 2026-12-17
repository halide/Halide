#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_REWRITES_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_REWRITES_H

// Primitive rewrites on `ScheduleTree` that tactics compose. Each one checks its preconditions and
// the Func's `ScheduleLock`s, and returns false if they do not hold.

#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "schedule/Schedule.h"
#include "synthesis/Legalize.h"

#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Inlines pure single-stage `func_idx` into all consumers when unlocked and unanchored.
bool place_inline(ScheduleTree &tree, const FuncGraphInfo &dag, int func_idx);

// Materializes `func_idx` at `ComputeRoot` with a safe hardware-bound loop schedule.
bool place_root(ScheduleTree &tree,
                const FuncGraphInfo &dag,
                const TraceReport *trace,
                const Target &target,
                const HardwareProfile &hw,
                const GrammarConfig &gtune,
                int func_idx);

// Attaches `func_idx` via `ComputeAt(host_func, at_var)` in `mem_type` with optional hoisting.
bool place_compute_at(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      int func_idx,
                      const std::string &host_func,
                      const std::string &at_var,
                      MemoryType mem_type = MemoryType::Auto,
                      bool hoist_storage = false);

// Attaches `func_idx` as a folded sliding-window ring `StoreAt(host_func, store_var)` +
// `ComputeAt(host_func, compute_var)` + `fold_storage(fold_dim, fold_factor)`.
bool place_sliding_window(ScheduleTree &tree,
                          const FuncGraphInfo &dag,
                          int func_idx,
                          const std::string &host_func,
                          const std::string &store_var,
                          const std::string &compute_var,
                          const std::string &fold_dim,
                          int fold_factor);

// Splits a subset of `func_idx`'s consumers into an independent `clone_in` (`SplitCone`) node.
bool add_clone_in(ScheduleTree &tree,
                  const FuncGraphInfo &dag,
                  int func_idx,
                  const std::vector<std::string> &consumers,
                  const std::string &anchor_func,
                  const std::string &compute_var,
                  const std::string &store_var,
                  MemoryType mem_type,
                  int vec_lanes,
                  bool hoist_storage,
                  uint64_t est_bytes = 0);

// Attaches a `WrapEdge` (`.in()` / `.in().in()`) staging node onto `func_idx`.
bool add_wrapper_in(ScheduleTree &tree,
                    const FuncGraphInfo &dag,
                    int func_idx,
                    StagingSpec wrap_spec);

// Wraps a root scatter/reduction `func_idx` in `SelfWrapRoot` (`f.in()` outer wrapper).
bool add_self_wrapper(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      int func_idx,
                      const std::string &outer_var,
                      MemoryType mem_type,
                      int vec_lanes);

// Enables associative `.rfactor(rvar, u)` decomposition on `stage_idx` of `func_idx`.
bool set_rfactor(ScheduleTree &tree,
                 const FuncGraphInfo &dag,
                 int func_idx,
                 int stage_idx,
                 const std::string &rvar_name,
                 int factor,
                 bool vectorize_intermediate = true);

// Replaces `stage_plan.stage_index` on `func_idx` with a complete loop tile/order plan.
bool set_stage_loops(ScheduleTree &tree,
                     const FuncGraphInfo &dag,
                     int func_idx,
                     StageScheduleSpec stage_plan);

// Binds loop execution annotations and target-specific directives onto `func_idx` / `stage_idx`.
bool set_loop_bindings(ScheduleTree &tree,
                       int func_idx,
                       int stage_idx,
                       const std::vector<LoopBinding> &bindings,
                       const std::vector<TargetDirective> &stage_directives = {},
                       const std::vector<TargetDirective> &func_directives = {},
                       MemoryType mem_override = MemoryType::Auto);

// Permutes storage layout (`reorder_storage`) and applies or clears `align_storage`.
bool set_storage_layout(ScheduleTree &tree,
                        int func_idx,
                        const std::vector<std::string> &storage_order,
                        const std::string &align_dim,
                        int align_modulus,
                        bool reset_storage_order = false,
                        bool clear_alignment = false);

// Binds storage order, alignment, memory type, and extent/storage bounds onto `func_idx`.
bool bind_storage(ScheduleTree &tree,
                  int func_idx,
                  const std::vector<std::string> &storage_order,
                  const std::string &align_dim,
                  int align_modulus = 0,
                  bool reset_storage_order = false,
                  bool clear_alignment = false,
                  MemoryType mem_type = MemoryType::Auto,
                  bool set_mem_type = false,
                  const std::vector<BoundExtentSpec> &bound_extents = {},
                  bool replace_bounds = false);

// Pairs `func_idx` with `peer_func` at `var_name` via `.compute_with(...)`.
bool fuse_siblings(ScheduleTree &tree,
                   const FuncGraphInfo &dag,
                   int func_idx,
                   const std::string &peer_func,
                   const std::string &var_name,
                   LoopAlignStrategy align = LoopAlignStrategy::Auto);

// Attaches or updates a `StagingSpec` (`WrapEdge`, `SelfWrapRoot`, `SplitCone`, `FactorReduction`).
bool apply_staging_spec(ScheduleTree &tree,
                        const FuncGraphInfo &dag,
                        int func_idx,
                        StagingSpec spec,
                        bool replace_matching = false);

// Attaches or replaces `.specialize(...)` specs and guards on `func_idx` (honoring `ScheduleLock::Stages`).
bool specialize_func(ScheduleTree &tree,
                     int func_idx,
                     const std::vector<DimSpecializationSpec> &dim_specs,
                     const std::vector<ParamGuardSpec> &param_guards,
                     const std::vector<StageSpecialization> &stage_specs,
                     bool replace = true);

// Replaces `func_idx`'s `FuncScheduleSpec` when none of `required_unlocked_mask` is locked.
bool replace_func_spec(ScheduleTree &tree,
                       const FuncGraphInfo &dag,
                       int func_idx,
                       FuncScheduleSpec new_spec,
                       uint32_t required_unlocked_mask = ScheduleLock::None);

// Updates one stage split's integer factor (honoring `ScheduleLock::Stages`, `SplitFactors`,
//  and `Storage`), keeping `tile_x`/`tile_y` and `fold_storage` consistent.
bool set_split_factor(ScheduleTree &tree,
                      int func_idx,
                      int stage_idx,
                      size_t split_idx,
                      int new_factor,
                      int FuncScheduleSpec::*tile_field = nullptr,
                      const std::string &fold_dim = {});

// Sets `never_partition_all` on `func_idx` (honoring `ScheduleLock::Stages`).
bool set_never_partition(ScheduleTree &tree, int func_idx, bool value = true);

// Appends a CPU `.prefetch(...)` directive on `stage_idx` (honoring `ScheduleLock::Stages`).
bool add_prefetch(ScheduleTree &tree, int func_idx, int stage_idx, PrefetchSpec prefetch);

// Hoists `func_idx` to `ComputeRoot` while keeping its existing stage loop nest intact
//  (used when upstream producers are still anchored to its stage loops).
bool place_root_keep_loops(ScheduleTree &tree,
                           const FuncGraphInfo &dag,
                           int func_idx,
                           bool parallelize_outermost = false);

// Clears `compute_with` links targeting or originating from `func_name`.
void clear_compute_with_links(ScheduleTree &tree, const std::string &func_name);

// Schedule-tree & stage-loop structural queries and in-place loop mutations.
FuncBitSet compute_anchored_func_mask(const FuncGraphInfo &dag, const ScheduleTree &tree);
FuncBitSet compute_attached_host_mask(const FuncGraphInfo &dag, const ScheduleTree &tree);
bool is_var_referenced_externally(const ScheduleTree &tree,
                                  const std::string &func_name,
                                  const std::string &var_name);
bool has_upstream_attached_producers(const ScheduleTree &tree, const std::string &func_name);
LoopAnnotation get_loop_annotation(const StageScheduleSpec &st, const std::string &var);
void set_loop_annotation(StageScheduleSpec &st,
                         const std::string &var,
                         LoopAnnotation ann,
                         bool is_rvar = false);
bool is_fused_source_var(const StageScheduleSpec &st, const std::string &var);
void split_loop_in_place(StageScheduleSpec &st,
                         const std::string &var,
                         const std::string &outer,
                         const std::string &inner,
                         int factor,
                         TailStrategy tail,
                         bool is_rvar);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_REWRITES_H
