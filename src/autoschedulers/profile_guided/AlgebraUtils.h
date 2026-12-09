#ifndef HALIDE_PROFILE_GUIDED_ALGEBRA_UTILS_H
#define HALIDE_PROFILE_GUIDED_ALGEBRA_UTILS_H

// Small `Expr` queries and rewrites shared by `Analyzer` and `ProgramAlgebra`.

#include "HalidePlugin.h"

#include <set>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Number of IR nodes in `e`, counting stops shortly after exceeding `limit`.
int expr_node_count_bounded(const Expr &e, int limit);

// Substitutes every `Let` whose (already unfolded) value has at most `max_let_nodes` IR nodes.
Expr unfold_small_lets(const Expr &e, int max_let_nodes = 32);

// True if `e` reads memory (`Load`, Halide/Image `Call`, or a let variable bound to such an
// expression in `let_load_scope`).
bool expr_has_data_load(const Expr &e, Scope<int> &let_load_scope);

// True if `e` references any variable named in `vars`.
bool expr_uses_any_var(const Expr &e, const std::set<std::string> &vars);

// True if `name` is a transcendental math extern (`sin_f32`, `fast_exp`, `halide_log`, ...).
bool is_transcendental_name(const std::string &name);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ALGEBRA_UTILS_H
