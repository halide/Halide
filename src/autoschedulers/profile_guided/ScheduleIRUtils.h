#ifndef HALIDE_PROFILE_GUIDED_SCHEDULE_IR_UTILS_H
#define HALIDE_PROFILE_GUIDED_SCHEDULE_IR_UTILS_H

// Helpers shared by `ScheduleTree::apply_to_pipeline`, virtual-node lowering (`VirtualNodes`),
// and `.schedule.h` emission (`ScheduleEmitter`), so all three resolve names and directives the
// same way.

#include "ScheduleTree.h"

#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Halide binds at most three GPU block and three GPU thread loops per stage; further
// `GPUBlock` / `GPUThread` bindings are dropped.
constexpr int kMaxGpuLoopDims = 3;

// An rfactor intermediate with between `kRFactorMinVectorSlices` and `kRFactorMaxWholeVectorSlices`
// partial results is vectorized across all of them; with more it is vectorized at the natural
// vector width, and with fewer it is not vectorized.
constexpr int64_t kRFactorMinVectorSlices = 2;
constexpr int64_t kRFactorMaxWholeVectorSlices = 16;

// Returns the loop name without its `func.sN.` qualifier (`"f.s0.x"` -> `"x"`).
std::string short_dim_name(const std::string &qualified_dim);

// True when `dim_var` is `name` or a qualified name ending in `".name"`.
bool dim_name_matches(const std::string &dim_var, const std::string &name);

// The first loop in `dims` whose name matches `var_name` (see `dim_name_matches`), or nullptr.
const Dim *find_dims_entry(const std::vector<Dim> &dims, const std::string &var_name);

// True when `var_name` is an RVar loop of any stage of `f`. The `__outermost` / `__root`
// sentinels are never RVars.
bool is_rvar_on_func(const Func &f, const std::string &var_name);

// `f.compute_at(anchor, var)`, `f.store_at(anchor, var)`, and `f.hoist_storage(anchor, var)`,
// resolving `var_name` to a Var or RVar of `anchor`. An empty name or `__outermost` means
// `Var::outermost()`; `__root` means `store_root()` / `hoist_storage_root()`.
void compute_at_target(Func &f, const Func &anchor, const std::string &var_name);
void store_at_target(Func &f, const Func &anchor, const std::string &var_name);
void hoist_storage_target(Func &f, const Func &anchor, const std::string &var_name);

// True for the anchor names that `resolve_legal_hoist_var` returns unchanged.
bool is_hoist_sentinel(const std::string &anchor_var);

// Given, per stage of the anchor Func, the loops from `anchor_var` outward up to and including
// the first parallel/vectorized/GPU loop, returns the outermost loop present in every chain, or
// `anchor_var` when there is none. Hoisting storage there never introduces a cross-thread race.
std::string select_legal_hoist_var(const std::vector<std::vector<std::string>> &chains,
                                   const std::string &anchor_var);

// `select_legal_hoist_var` over the current loop nests of `anchor`'s stages.
std::string resolve_legal_hoist_var(const Func &anchor, const std::string &anchor_var);

// RVar splits only support `GuardWithIf` (or `Auto`), and update stages cannot use `ShiftInwards`.
TailStrategy sanitize_tail_strategy(TailStrategy tail, bool is_rvar, int stage_index);

// Determines whether `st.reorder_vars` was authored against pre-fuse loop names
// (e.g. `reorder(xi, yi, xo, yo)` followed by `fuse(xo, yo, tile_xy)`) rather than post-fuse loop
// names (`fuse` first, then `reorder(xi, yi, tile_xy)`). `has_dim(name)` reports whether the stage
// currently has a loop called `name`.
template<typename HasDim>
bool should_reorder_before_fuse(const StageScheduleSpec &st, HasDim has_dim) {
    if (st.fuses.empty() || st.reorder_vars.size() < 2) {
        return false;
    }
    for (const auto &rv : st.reorder_vars) {
        if (rv != "__outermost" && !has_dim(rv)) {
            for (const auto &fu : st.fuses) {
                if (fu.fused_var == rv) {
                    return false;
                }
            }
        }
    }
    for (const auto &fu : st.fuses) {
        for (const auto &rv : st.reorder_vars) {
            if ((fu.var1 != fu.fused_var && rv == fu.var1) ||
                (fu.var2 != fu.fused_var && rv == fu.var2)) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SCHEDULE_IR_UTILS_H
