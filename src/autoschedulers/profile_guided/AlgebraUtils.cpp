#include "AlgebraUtils.h"

#include <map>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

Expr unfold_small_lets_in_env(const Expr &e,
                              const std::map<std::string, Expr> &let_env,
                              int max_let_nodes) {
    if (!e.defined()) {
        return e;
    }
    return mutate_with(
        e,
        [&](auto *self, const Let *op) -> Expr {
            Expr new_val = self->mutate(op->value);
            if (expr_node_count_bounded(new_val, max_let_nodes) <= max_let_nodes) {
                std::map<std::string, Expr> next_env = let_env;
                next_env[op->name] = new_val;
                return unfold_small_lets_in_env(op->body, next_env, max_let_nodes);
            }
            return Let::make(op->name, new_val, self->mutate(op->body));
        },
        [&](auto *, const Variable *op) -> Expr {
            auto it = let_env.find(op->name);
            return (it != let_env.end()) ? it->second : Expr(op);
        });
}

}  // namespace

int expr_node_count_bounded(const Expr &e, int limit) {
    if (!e.defined()) {
        return 0;
    }
    int count = 0;
    visit_with(e, [&](auto *self, const auto *op) {
        if (++count <= limit) {
            self->visit_base(op);
        }
    });
    return count;
}

Expr unfold_small_lets(const Expr &e, int max_let_nodes) {
    return unfold_small_lets_in_env(e, {}, max_let_nodes);
}

bool expr_has_data_load(const Expr &e, Scope<int> &let_load_scope) {
    if (!e.defined()) {
        return false;
    }
    bool found = false;
    visit_with(
        e,
        [&](auto *, const Let *op) {
            const bool val_has = expr_has_data_load(op->value, let_load_scope);
            ScopedBinding<int> bind(let_load_scope, op->name, val_has ? 1 : 0);
            if (expr_has_data_load(op->body, let_load_scope)) {
                found = true;
            }
        },
        [&](auto *, const Variable *op) {
            if (let_load_scope.contains(op->name) && let_load_scope.get(op->name) != 0) {
                found = true;
            }
        },
        [&](auto *self, const Load *op) {
            found = true;
            self->visit_base(op);
        },
        [&](auto *self, const Call *op) {
            if (op->call_type == Call::Halide || op->call_type == Call::Image) {
                found = true;
            }
            self->visit_base(op);
        });
    return found;
}

bool expr_uses_any_var(const Expr &e, const std::set<std::string> &vars) {
    if (!e.defined() || vars.empty()) {
        return false;
    }
    bool used = false;
    visit_with(e, [&](auto *self, const Variable *op) {
        if (vars.count(op->name) > 0) {
            used = true;
        }
        self->visit_base(op);
    });
    return used;
}

bool is_transcendental_name(const std::string &name) {
    static const char *const kPrefixes[] = {
        "sin_", "cos_", "tan_", "asin_", "acos_", "atan_",
        "atan2_", "sinh_", "cosh_", "tanh_", "asinh_", "acosh_",
        "atanh_", "exp_", "log_", "pow_", "sqrt_", "rsqrt_",
        "hypot_", "erf_", "fast_exp", "fast_log", "fast_pow", "fast_sin",
        "fast_cos", "halide_exp", "halide_log"};
    for (const char *prefix : kPrefixes) {
        if (starts_with(name, prefix)) {
            return true;
        }
    }
    return false;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
