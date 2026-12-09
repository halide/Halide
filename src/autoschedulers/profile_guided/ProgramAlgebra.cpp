#include "ProgramAlgebra.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <unordered_set>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

int64_t sat_mul_i64(int64_t a, int64_t b) {
    if (a <= 0 || b <= 0) {
        return 0;
    }
    constexpr int64_t kMax = std::numeric_limits<int64_t>::max() / 2;
    return (a > kMax / b) ? kMax : (a * b);
}

int64_t floor_div_i64(int64_t num, int64_t den) {
    if (den <= 0) {
        return num;
    }
    int64_t q = num / den;
    int64_t r = num % den;
    if (r != 0 && ((r < 0) != (den < 0))) {
        --q;
    }
    return q;
}

bool expr_has_narrow_type(const Expr &e) {
    if (!e.defined()) {
        return false;
    }
    bool has_narrow = false;
    visit_with(e, [&](auto *self, const auto *op) {
        if (has_narrow) {
            return;
        }
        using NodeT = std::decay_t<decltype(*op)>;
        if constexpr (std::is_base_of_v<BaseExprNode, NodeT>) {
            if (op->type.bits() > 1 && op->type.bits() <= 16 && !op->type.is_float()) {
                has_narrow = true;
                return;
            }
        }
        self->visit_base(op);
    });
    return has_narrow;
}

int count_var_occurrences(const Expr &e, const std::string &var_name) {
    if (!e.defined() || var_name.empty()) {
        return 0;
    }
    int count = 0;
    visit_with(e, [&](auto *self, const Variable *op) {
        if (op->name == var_name) {
            ++count;
        }
        self->visit_base(op);
    });
    return count;
}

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

Expr unfold_small_lets_impl(const Expr &e,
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
                return unfold_small_lets_impl(op->body, next_env, max_let_nodes);
            }
            return Let::make(op->name, new_val, self->mutate(op->body));
        },
        [&](auto *, const Variable *op) -> Expr {
            auto it = let_env.find(op->name);
            return (it != let_env.end()) ? it->second : Expr(op);
        });
}

Expr unfold_small_lets(const Expr &e, int max_let_nodes) {
    std::map<std::string, Expr> empty_env;
    return unfold_small_lets_impl(e, empty_env, max_let_nodes);
}

bool expr_contains_data_load(const Expr &e, Scope<int> &let_load_scope) {
    if (!e.defined()) {
        return false;
    }
    bool found = false;
    visit_with(
        e,
        [&](auto *, const Let *op) {
            const bool val_has = expr_contains_data_load(op->value, let_load_scope);
            ScopedBinding<int> bind(let_load_scope, op->name, val_has ? 1 : 0);
            if (expr_contains_data_load(op->body, let_load_scope)) {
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

bool expr_uses_any(const Expr &e, const std::set<std::string> &vars) {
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

void collect_referenced_vars(const Expr &e,
                             const std::map<std::string, int> &var_to_ordinal,
                             std::set<int> &ordinals_out,
                             uint32_t &mask_out) {
    if (!e.defined()) {
        return;
    }
    visit_with(e, [&](auto *self, const Variable *op) {
        auto it = var_to_ordinal.find(op->name);
        if (it != var_to_ordinal.end()) {
            ordinals_out.insert(it->second);
            if (it->second >= 0 && it->second < 32) {
                mask_out |= (uint32_t{1} << it->second);
            }
        }
        self->visit_base(op);
    });
}

int extract_var_phase_period(const Expr &e, const std::string &var_name, int max_period = 16) {
    if (!e.defined() || var_name.empty()) {
        return 1;
    }
    const std::set<std::string> target_set{var_name};
    int period = 1;
    auto record_m = [&](const Expr &lhs, int64_t m) {
        if (m >= 2 && m <= max_period && expr_uses_any(lhs, target_set)) {
            const int next = std::lcm(period, static_cast<int>(m));
            if (next <= max_period) {
                period = next;
            }
        }
    };
    visit_with(
        e,
        [&](auto *self, const Mod *op) {
            if (auto m = as_const_int(op->b)) {
                record_m(op->a, *m);
            }
            self->visit_base(op);
        },
        [&](auto *self, const Div *op) {
            if (auto m = as_const_int(op->b)) {
                record_m(op->a, *m);
            }
            self->visit_base(op);
        },
        [&](auto *self, const Call *op) {
            if (op->is_intrinsic(Call::shift_right) && op->args.size() == 2) {
                if (auto sh = as_const_int(op->args[1]); sh && *sh >= 1 && *sh <= 4) {
                    record_m(op->args[0], int64_t{1} << static_cast<int>(*sh));
                }
            }
            self->visit_base(op);
        });
    return period;
}

// Uses `solve_expression`, `IRMatcher`, and finite differences / `derivative_bounds` to extract
// rational affine coordinates `floor((p * u + offset) / q)` for single-variable index expressions,
// handling nested forms like `2 * (x + 3) - 1`, `(x + 4) / 2`, and `(x << 2) + 3`.
bool try_match_single_var_rational_affine(const Expr &simplified_in,
                                          const std::string &var_name,
                                          int &out_num,
                                          int &out_den,
                                          int64_t &out_min_off,
                                          int64_t &out_max_off) {
    Expr e = simplified_in;
    if (count_var_occurrences(simplified_in, var_name) >= 2) {
        SolverResult solved = solve_expression(simplified_in, var_name);
        if (solved.result.defined()) {
            e = simplify(solved.result);
        }
    }

    // Strip outer constant additive offset `e_core + c` or `e_core - c`.
    int64_t outer_off = 0;
    IRMatcher::Wild<0> wx;
    IRMatcher::WildConst<0> wc0;
    IRMatcher::WildConst<1> wc1;
    Type et = e.type();
    if (et.is_int() && et.lanes() == 1) {
        if (const Add *add = e.as<Add>()) {
            if (auto c = as_const_int(add->b)) {
                outer_off = *c;
                e = add->a;
            } else if (auto c2 = as_const_int(add->a)) {
                outer_off = *c2;
                e = add->b;
            }
        } else if (const Sub *sub = e.as<Sub>()) {
            if (auto c = as_const_int(sub->b)) {
                outer_off = -(*c);
                e = sub->a;
            }
        }
    }

    auto finish_exact = [&](int p, int q, int64_t inner_off) -> bool {
        if (p <= 0 || p > 256 || q <= 0 || q > 256) {
            return false;
        }
        const int g = std::gcd(p, q);
        p /= g;
        q /= g;
        const int64_t total_num_off = inner_off / g + outer_off * q;
        out_num = p;
        out_den = q;
        out_min_off = total_num_off;
        out_max_off = total_num_off;
        return true;
    };

    if (const Variable *v = e.as<Variable>()) {
        if (v->name == var_name) {
            return finish_exact(1, 1, 0);
        }
    }

    // Match `u * p`, `(u + c0) * p`, `u / q`, `(u * p + c0) / q`, `(u + c0) / q`, shifts.
    auto match_var_linear = [&](auto &self_fn, const Expr &sub_e, int &mul_p, int64_t &add_c) -> bool {
        if (const Variable *v = sub_e.as<Variable>()) {
            if (v->name == var_name) {
                mul_p = 1;
                add_c = 0;
                return true;
            }
        }
        if (const Mul *m = sub_e.as<Mul>()) {
            if (const Variable *v = m->a.as<Variable>(); v && v->name == var_name) {
                if (auto c = as_const_int(m->b); c && *c >= 1 && *c <= 256) {
                    mul_p = static_cast<int>(*c);
                    add_c = 0;
                    return true;
                }
            }
            if (const Variable *v = m->b.as<Variable>(); v && v->name == var_name) {
                if (auto c = as_const_int(m->a); c && *c >= 1 && *c <= 256) {
                    mul_p = static_cast<int>(*c);
                    add_c = 0;
                    return true;
                }
            }
        }
        if (const Call *call = sub_e.as<Call>()) {
            if (call->is_intrinsic(Call::shift_left) && call->args.size() == 2) {
                if (const Variable *v = call->args[0].as<Variable>(); v && v->name == var_name) {
                    if (auto sh = as_const_int(call->args[1]); sh && *sh >= 0 && *sh <= 8) {
                        mul_p = 1 << static_cast<int>(*sh);
                        add_c = 0;
                        return true;
                    }
                }
            }
        }
        if (const Add *a = sub_e.as<Add>()) {
            int sub_p = 1;
            int64_t sub_c = 0;
            if (auto c = as_const_int(a->b); c && self_fn(self_fn, a->a, sub_p, sub_c)) {
                mul_p = sub_p;
                add_c = sub_c + *c;
                return true;
            }
            if (auto c = as_const_int(a->a); c && self_fn(self_fn, a->b, sub_p, sub_c)) {
                mul_p = sub_p;
                add_c = sub_c + *c;
                return true;
            }
        }
        if (const Sub *s = sub_e.as<Sub>()) {
            int sub_p = 1;
            int64_t sub_c = 0;
            if (auto c = as_const_int(s->b); c && self_fn(self_fn, s->a, sub_p, sub_c)) {
                mul_p = sub_p;
                add_c = sub_c - *c;
                return true;
            }
        }
        return false;
    };

    int lin_p = 1;
    int64_t lin_c = 0;
    if (match_var_linear(match_var_linear, e, lin_p, lin_c)) {
        return finish_exact(lin_p, 1, lin_c);
    }

    if (const Div *div = e.as<Div>()) {
        if (auto q = as_const_int(div->b); q && *q >= 1 && *q <= 256) {
            if (match_var_linear(match_var_linear, div->a, lin_p, lin_c)) {
                return finish_exact(lin_p, static_cast<int>(*q), lin_c);
            }
        }
    }
    if (const Call *call = e.as<Call>()) {
        if (call->is_intrinsic(Call::shift_right) && call->args.size() == 2) {
            if (auto sh = as_const_int(call->args[1]); sh && *sh >= 1 && *sh <= 8) {
                if (match_var_linear(match_var_linear, call->args[0], lin_p, lin_c)) {
                    return finish_exact(lin_p, 1 << static_cast<int>(*sh), lin_c);
                }
            }
        }
    }

    (void)wx;
    (void)wc0;
    (void)wc1;
    return false;
}

DimRelation analyze_single_dim_relation(const Expr &raw_arg,
                                        const std::vector<std::string> &pure_vars,
                                        const std::vector<std::string> &rvars,
                                        const std::map<std::string, int> &var_to_ordinal,
                                        int64_t prod_dim_extent,
                                        int max_let_nodes) {
    DimRelation rel;
    if (!raw_arg.defined()) {
        return rel;
    }

    Expr unfolded = unfold_small_lets(raw_arg, max_let_nodes);
    Expr simplified = simplify(unfolded);

    Scope<int> let_load_scope;
    const bool has_load = expr_contains_data_load(unfolded, let_load_scope);

    std::set<int> used_ordinals;
    collect_referenced_vars(simplified, var_to_ordinal, used_ordinals, rel.var_dep_mask);
    const int n_pure = static_cast<int>(pure_vars.size());
    for (int ord : used_ordinals) {
        if (ord >= n_pure) {
            rel.depends_on_rvar = true;
        }
    }

    if (has_load) {
        // Check whether static value bounds prove a bounded gather interval (e.g. `clamp(lut_val, 0, 15)`).
        Interval iv = bounds_of_expr_in_scope(simplified, Scope<Interval>::empty_scope());
        auto lo = iv.min.defined() ? as_const_int(simplify(iv.min)) : std::nullopt;
        auto hi = iv.max.defined() ? as_const_int(simplify(iv.max)) : std::nullopt;
        if (lo && hi && *hi >= *lo &&
            (prod_dim_extent <= 0 || (*hi - *lo + 1) < prod_dim_extent)) {
            rel.kind = CoordKind::BoundedGather;
            rel.min_offset = *lo;
            rel.max_offset = *hi;
        } else {
            rel.kind = CoordKind::UnboundedGather;
        }
        if (used_ordinals.size() == 1) {
            rel.var_ordinal = *used_ordinals.begin();
        }
        return rel;
    }

    if (used_ordinals.empty()) {
        rel.kind = CoordKind::Invariant;
        if (auto c = as_const_int(simplified)) {
            rel.min_offset = *c;
            rel.max_offset = *c;
        }
        return rel;
    }

    if (used_ordinals.size() == 1) {
        const int ord = *used_ordinals.begin();
        rel.var_ordinal = ord;
        const std::string &vname = (ord < n_pure) ? pure_vars[ord] : rvars[ord - n_pure];
        rel.phase_period = extract_var_phase_period(simplified, vname);

        int p = 1, q = 1;
        int64_t lo = 0, hi = 0;
        if (try_match_single_var_rational_affine(simplified, vname, p, q, lo, hi)) {
            rel.kind = CoordKind::Affine;
            rel.scale_num = p;
            rel.scale_den = q;
            rel.min_offset = lo;
            rel.max_offset = hi;
            return rel;
        }

        // Check `clamp(u + c, ...)` or general monotonic expressions via `libHalide` `is_monotonic`.
        Monotonic mono = is_monotonic(simplified, vname);
        if (mono == Monotonic::Increasing || mono == Monotonic::Decreasing) {
            ConstantInterval deriv = derivative_bounds(simplified, vname);
            if (deriv.min_defined && deriv.max_defined && deriv.min == 1 && deriv.max == 1) {
                rel.kind = CoordKind::Affine;
                rel.scale_num = 1;
                rel.scale_den = 1;
                return rel;
            }
            rel.kind = CoordKind::Monotone;
            return rel;
        }
    }

    // Multi-variable expression (e.g., `x + rx` convolution stencil or `2*x + rx`):
    // If exactly one pure var `v` and >= 1 RVars appear linearly (`p*v + r_expr`), extract `v`'s
    // affine base and record the RVar dependence in `var_dep_mask` / `depends_on_rvar`.
    int single_pure_ord = -1;
    int pure_count = 0;
    for (int ord : used_ordinals) {
        if (ord < n_pure) {
            single_pure_ord = ord;
            ++pure_count;
        }
    }
    if (pure_count == 1 && single_pure_ord >= 0) {
        const std::string &pv = pure_vars[single_pure_ord];
        ConstantInterval d_pv = derivative_bounds(simplified, pv);
        if (d_pv.min_defined && d_pv.max_defined && d_pv.min >= 1 && d_pv.min == d_pv.max &&
            d_pv.min <= 64) {
            rel.kind = CoordKind::Affine;
            rel.var_ordinal = single_pure_ord;
            rel.scale_num = static_cast<int>(d_pv.min);
            rel.scale_den = 1;
            rel.phase_period = extract_var_phase_period(simplified, pv);
            return rel;
        }
        Monotonic mono = is_monotonic(simplified, pv);
        if (mono == Monotonic::Increasing || mono == Monotonic::Decreasing) {
            rel.kind = CoordKind::Monotone;
            rel.var_ordinal = single_pure_ord;
            return rel;
        }
    }

    rel.kind = CoordKind::Monotone;
    return rel;
}

bool is_transcendental_extern_name(const std::string &name) {
    static const char *const kPrefixes[] = {
        "sin_", "cos_", "tan_", "asin_", "acos_", "atan_",
        "atan2_", "sinh_", "cosh_", "tanh_", "asinh_", "acosh_",
        "atanh_", "exp_", "log_", "pow_", "sqrt_", "rsqrt_",
        "hypot_", "erf_", "fast_exp", "fast_log", "fast_pow", "fast_sin",
        "fast_cos", "halide_exp", "halide_log"};
    for (const char *prefix : kPrefixes) {
        if (name.rfind(prefix, 0) == 0 || name == prefix) {
            return true;
        }
    }
    return false;
}

void classify_type_op(Type t, int64_t count, OpSpectrum &ops) {
    const int elem_bytes = std::max(1, t.element_of().bytes());
    if (t.bits() >= 8) {
        ops.min_elem_bytes = std::min(ops.min_elem_bytes, elem_bytes);
    }
    if (t.is_float()) {
        if (t.bits() <= 16) {
            ops.fp16_ops += count;
        } else {
            ops.fp32_ops += count;
        }
    } else if (t.bits() > 1 && t.bits() <= 16) {
        ops.narrow_int_ops += count;
    } else {
        ops.int32_ops += count;
    }
}

void accumulate_op_spectrum(const Expr &canonical_expr,
                            OpSpectrum &ops,
                            std::unordered_set<const IRNode *> &visited_lets) {
    if (!canonical_expr.defined()) {
        return;
    }
    visit_with(
        canonical_expr,
        [&](auto *self, const Let *op) {
            if (visited_lets.insert(op).second) {
                self->visit_base(op);
            }
        },
        [&](auto *self, const Add *op) {
            classify_type_op(op->type, 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Sub *op) {
            classify_type_op(op->type, 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Mul *op) {
            classify_type_op(op->type, 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Div *op) {
            classify_type_op(op->type, 2, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Mod *op) {
            classify_type_op(op->type, 2, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Min *op) {
            classify_type_op(op->type, 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Max *op) {
            classify_type_op(op->type, 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const EQ *op) {
            classify_type_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const NE *op) {
            classify_type_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const LT *op) {
            classify_type_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const LE *op) {
            classify_type_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const GT *op) {
            classify_type_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const GE *op) {
            classify_type_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const And *op) {
            ops.int32_ops += 1;
            self->visit_base(op);
        },
        [&](auto *self, const Or *op) {
            ops.int32_ops += 1;
            self->visit_base(op);
        },
        [&](auto *self, const Not *op) {
            ops.int32_ops += 1;
            self->visit_base(op);
        },
        [&](auto *self, const Select *op) {
            ops.select_ops += 1;
            self->visit_base(op);
        },
        [&](auto *self, const Cast *op) {
            if (!op->is_reinterpret()) {
                if (op->value.type().bits() >= 8) {
                    ops.min_elem_bytes = std::min(ops.min_elem_bytes, op->value.type().element_of().bytes());
                }
                classify_type_op(op->type, 1, ops);
            }
            self->visit_base(op);
        },
        [&](auto *self, const Load *op) {
            ops.loads += 1;
            if (op->type.bits() >= 8) {
                ops.min_elem_bytes = std::min(ops.min_elem_bytes, op->type.element_of().bytes());
            }
            self->visit_base(op);
        },
        [&](auto *self, const Call *op) {
            if (op->type.bits() >= 8) {
                ops.min_elem_bytes = std::min(ops.min_elem_bytes, op->type.element_of().bytes());
            }
            if (op->call_type == Call::Halide || op->call_type == Call::Image) {
                ops.loads += 1;
            } else if (op->is_intrinsic(Call::widening_mul)) {
                ops.widening_macc_ops += 1;
                for (const Expr &a : op->args) {
                    if (a.type().bits() >= 8) {
                        ops.min_elem_bytes = std::min(ops.min_elem_bytes, a.type().element_of().bytes());
                    }
                }
            } else if (op->is_intrinsic(Call::widen_right_add) ||
                       op->is_intrinsic(Call::widening_add)) {
                ops.widening_macc_ops += 1;
            } else if (op->call_type == Call::PureExtern ||
                       op->call_type == Call::Extern ||
                       op->call_type == Call::ExternCPlusPlus) {
                if (is_transcendental_extern_name(op->name)) {
                    ops.transcendental_ops += 1;
                } else {
                    classify_type_op(op->type, 2, ops);
                }
            } else if (!op->is_intrinsic(Call::likely) &&
                       !op->is_intrinsic(Call::likely_if_innermost) &&
                       !op->is_intrinsic(Call::promise_clamped) &&
                       !op->is_intrinsic(Call::return_second)) {
                classify_type_op(op->type, 1, ops);
            }
            self->visit_base(op);
        });
}

AssocOpKind classify_associative_op_kind(const AssociativeOp &assoc) {
    if (!assoc.associative() || assoc.pattern.ops.empty()) {
        return AssocOpKind::None;
    }
    const Expr &op_expr = assoc.pattern.ops[0];
    if (!op_expr.defined()) {
        return AssocOpKind::Other;
    }
    if (op_expr.as<Add>()) {
        return AssocOpKind::Sum;
    }
    if (op_expr.as<Mul>()) {
        return AssocOpKind::Prod;
    }
    if (op_expr.as<Min>()) {
        return AssocOpKind::Min;
    }
    if (op_expr.as<Max>()) {
        return AssocOpKind::Max;
    }
    if (const Call *c = op_expr.as<Call>()) {
        if (c->is_intrinsic(Call::widen_right_add) || c->is_intrinsic(Call::widening_add) ||
            c->is_intrinsic(Call::saturating_add)) {
            return AssocOpKind::Sum;
        }
    }
    return AssocOpKind::Other;
}

Type peel_widening_source_type(const Expr &e) {
    if (!e.defined()) {
        return Float(32);
    }
    if (const Cast *c = e.as<Cast>()) {
        if (!c->is_reinterpret() && c->value.type().bits() < c->type.bits() &&
            c->value.type().bits() >= 8) {
            return c->value.type().element_of();
        }
    }
    return e.type().element_of();
}

// Detects bilinear multiply-accumulate structure (`a * b`, `widening_mul(a, b)`, `fma(a, b, c)`)
// inside `canonical_rhs` where both `a` and `b` reference `rvar_set`, extracting narrow source types.
bool match_bilinear_product_operands(const Expr &canonical_rhs,
                                     const std::set<std::string> &rvar_set,
                                     Type &lhs_t_out,
                                     Type &rhs_t_out) {
    if (!canonical_rhs.defined() || rvar_set.empty()) {
        return false;
    }
    bool matched = false;
    auto check_pair = [&](const Expr &a, const Expr &b) {
        if (matched) {
            return;
        }
        if (expr_uses_any(a, rvar_set) && expr_uses_any(b, rvar_set)) {
            lhs_t_out = peel_widening_source_type(a);
            rhs_t_out = peel_widening_source_type(b);
            matched = true;
        }
    };

    IRMatcher::Wild<0> wa;
    IRMatcher::Wild<1> wb;
    IRMatcher::Wild<2> wc;
    IRMatcher::MatcherState mstate;
    // Check top-level `IRMatcher` patterns first, then walk nested subtrees.
    auto pat_add_mul = IRMatcher::add(wc, IRMatcher::mul(wa, wb));
    auto pat_mul_add = IRMatcher::add(IRMatcher::mul(wa, wb), wc);
    if (canonical_rhs.get() != nullptr &&
        (pat_add_mul.match<0>(*canonical_rhs.get(), mstate) ||
         pat_mul_add.match<0>(*canonical_rhs.get(), mstate))) {
        check_pair(Expr(mstate.bindings[0]), Expr(mstate.bindings[1]));
        if (matched) {
            return true;
        }
    }

    visit_with(
        canonical_rhs,
        [&](auto *self, const Mul *op) {
            check_pair(op->a, op->b);
            if (!matched) {
                self->visit_base(op);
            }
        },
        [&](auto *self, const Call *op) {
            if ((op->is_intrinsic(Call::widening_mul) || op->is_intrinsic(Call::widen_right_mul)) &&
                op->args.size() == 2) {
                check_pair(op->args[0], op->args[1]);
            } else if (op->name == "fma" && op->args.size() == 3) {
                check_pair(op->args[0], op->args[1]);
            }
            if (!matched) {
                self->visit_base(op);
            }
        });
    return matched;
}

struct SimpleCallSite {
    std::string name;
    Call::CallType call_type = Call::Halide;
    std::vector<Expr> args;
};

void collect_calls(const Expr &e, std::vector<SimpleCallSite> &out) {
    if (!e.defined()) {
        return;
    }
    std::unordered_set<const IRNode *> seen;
    visit_with(e, [&](auto *self, const Call *op) {
        if (!seen.insert(op).second) {
            return;
        }
        self->visit_base(op);
        if (op->call_type == Call::Halide || op->call_type == Call::Image) {
            SimpleCallSite cs;
            cs.name = (op->call_type == Call::Halide && op->func.defined()) ?
                          Function(op->func).name() :
                          op->name;
            cs.call_type = op->call_type;
            cs.args = op->args;
            out.push_back(std::move(cs));
        }
    });
}

}  // namespace

Expr canonicalize_for_algebra(const Expr &e, int max_let_nodes) {
    if (!e.defined()) {
        return e;
    }
    Expr unfolded = unfold_small_lets(e, std::max(1, max_let_nodes));
    Expr simp = simplify(unfolded);
    return expr_has_narrow_type(simp) ? find_intrinsics(simp) : simp;
}

AccessRelation AccessRelation::identity(int num_dims) {
    AccessRelation r;
    r.producer_dims = std::max(0, num_dims);
    r.consumer_pure_dims = r.producer_dims;
    r.consumer_rvars = 0;
    r.call_site_count = 1;
    r.dims.resize(static_cast<size_t>(r.producer_dims));
    for (int d = 0; d < r.producer_dims; ++d) {
        DimRelation &dr = r.dims[static_cast<size_t>(d)];
        dr.kind = CoordKind::Affine;
        dr.var_ordinal = d;
        dr.depends_on_rvar = false;
        dr.var_dep_mask = (d < 32) ? (uint32_t{1} << d) : 0u;
        dr.scale_num = 1;
        dr.scale_den = 1;
        dr.min_offset = 0;
        dr.max_offset = 0;
    }
    return r;
}

AccessRelation AccessRelation::unify(const AccessRelation &a, const AccessRelation &b) {
    if (a.dims.empty()) {
        return b;
    }
    if (b.dims.empty()) {
        return a;
    }
    AccessRelation out;
    out.producer_dims = std::max(a.producer_dims, b.producer_dims);
    out.consumer_pure_dims = std::max(a.consumer_pure_dims, b.consumer_pure_dims);
    out.consumer_rvars = std::max(a.consumer_rvars, b.consumer_rvars);
    out.call_site_count = a.call_site_count + b.call_site_count;
    out.dims.resize(static_cast<size_t>(out.producer_dims));

    for (int d = 0; d < out.producer_dims; ++d) {
        if (d >= static_cast<int>(a.dims.size())) {
            out.dims[static_cast<size_t>(d)] = b.dims[static_cast<size_t>(d)];
            continue;
        }
        if (d >= static_cast<int>(b.dims.size())) {
            out.dims[static_cast<size_t>(d)] = a.dims[static_cast<size_t>(d)];
            continue;
        }
        const DimRelation &da = a.dims[static_cast<size_t>(d)];
        const DimRelation &db = b.dims[static_cast<size_t>(d)];
        DimRelation &dm = out.dims[static_cast<size_t>(d)];

        dm.depends_on_rvar = da.depends_on_rvar || db.depends_on_rvar;
        dm.var_dep_mask = da.var_dep_mask | db.var_dep_mask;
        dm.phase_period = std::min(64, std::lcm(std::max(1, da.phase_period), std::max(1, db.phase_period)));

        if (da.is_data_dependent() || db.is_data_dependent()) {
            dm.kind = (da.kind == CoordKind::UnboundedGather || db.kind == CoordKind::UnboundedGather) ?
                          CoordKind::UnboundedGather :
                          CoordKind::BoundedGather;
            dm.min_offset = std::min(da.min_offset, db.min_offset);
            dm.max_offset = std::max(da.max_offset, db.max_offset);
            dm.distinct_exprs = da.distinct_exprs + db.distinct_exprs;
            dm.var_ordinal = (da.var_ordinal == db.var_ordinal) ? da.var_ordinal : -1;
            continue;
        }

        if (da.kind == CoordKind::Invariant && db.kind == CoordKind::Invariant) {
            dm.kind = CoordKind::Invariant;
            dm.min_offset = std::min(da.min_offset, db.min_offset);
            dm.max_offset = std::max(da.max_offset, db.max_offset);
            continue;
        }

        if (da.kind == CoordKind::Affine && db.kind == CoordKind::Affine &&
            da.var_ordinal == db.var_ordinal && da.var_ordinal >= 0 &&
            da.scale_num == db.scale_num && da.scale_den == db.scale_den) {
            dm.kind = CoordKind::Affine;
            dm.var_ordinal = da.var_ordinal;
            dm.scale_num = da.scale_num;
            dm.scale_den = da.scale_den;
            dm.min_offset = std::min(da.min_offset, db.min_offset);
            dm.max_offset = std::max(da.max_offset, db.max_offset);
            continue;
        }

        dm.kind = CoordKind::Monotone;
        dm.var_ordinal = (da.var_ordinal == db.var_ordinal) ? da.var_ordinal : -1;
        dm.min_offset = std::min(da.min_offset, db.min_offset);
        dm.max_offset = std::max(da.max_offset, db.max_offset);
    }
    return out;
}

AccessRelation AccessRelation::compose(const AccessRelation &u_to_v,
                                       const AccessRelation &v_to_w) {
    AccessRelation out;
    out.producer_dims = u_to_v.producer_dims;
    out.consumer_pure_dims = v_to_w.consumer_pure_dims;
    out.consumer_rvars = v_to_w.consumer_rvars;
    out.call_site_count = static_cast<int>(
        std::min<int64_t>(1 << 20, sat_mul_i64(u_to_v.call_site_count, v_to_w.call_site_count)));
    out.dims.resize(static_cast<size_t>(out.producer_dims));

    for (int d = 0; d < out.producer_dims && d < static_cast<int>(u_to_v.dims.size()); ++d) {
        const DimRelation &du = u_to_v.dims[static_cast<size_t>(d)];
        DimRelation &dc = out.dims[static_cast<size_t>(d)];

        if (du.kind == CoordKind::Invariant) {
            dc = du;
            dc.var_ordinal = -1;
            dc.var_dep_mask = 0;
            dc.depends_on_rvar = false;
            continue;
        }

        // Propagate variable dependence bitmask through `v_to_w`.
        uint32_t mapped_mask = 0;
        bool mapped_rvar = false;
        bool any_unbounded_gather = (du.kind == CoordKind::UnboundedGather);
        bool any_bounded_gather = (du.kind == CoordKind::BoundedGather);
        for (int v_ord = 0; v_ord < std::min(32, v_to_w.producer_dims); ++v_ord) {
            if ((du.var_dep_mask & (uint32_t{1} << v_ord)) == 0 ||
                v_ord >= static_cast<int>(v_to_w.dims.size())) {
                continue;
            }
            const DimRelation &dv = v_to_w.dims[static_cast<size_t>(v_ord)];
            mapped_mask |= dv.var_dep_mask;
            mapped_rvar = mapped_rvar || dv.depends_on_rvar;
            any_unbounded_gather = any_unbounded_gather || (dv.kind == CoordKind::UnboundedGather);
            any_bounded_gather = any_bounded_gather || (dv.kind == CoordKind::BoundedGather);
        }

        if (du.is_data_dependent()) {
            dc.kind = du.kind;
            dc.var_dep_mask = mapped_mask;
            dc.depends_on_rvar = mapped_rvar;
            dc.min_offset = du.min_offset;
            dc.max_offset = du.max_offset;
            dc.distinct_exprs = static_cast<int>(
                std::min<int64_t>(1024, sat_mul_i64(du.distinct_exprs, v_to_w.call_site_count)));
            continue;
        }

        if (du.var_ordinal >= 0 && du.var_ordinal < u_to_v.consumer_pure_dims &&
            du.var_ordinal < static_cast<int>(v_to_w.dims.size())) {
            const DimRelation &dv = v_to_w.dims[static_cast<size_t>(du.var_ordinal)];
            dc.var_dep_mask = mapped_mask;
            dc.depends_on_rvar = mapped_rvar;

            if (dv.kind == CoordKind::Invariant) {
                dc.kind = CoordKind::Invariant;
                dc.var_ordinal = -1;
                dc.var_dep_mask = 0;
                dc.depends_on_rvar = false;
                dc.min_offset = floor_div_i64(du.scale_num * dv.min_offset + du.min_offset, du.scale_den);
                dc.max_offset = floor_div_i64(du.scale_num * dv.max_offset + du.max_offset, du.scale_den);
                continue;
            }

            if (dv.is_data_dependent()) {
                dc.kind = dv.kind;
                dc.var_ordinal = dv.var_ordinal;
                dc.min_offset = dv.min_offset;
                dc.max_offset = dv.max_offset;
                const int64_t span_u = std::max<int64_t>(1, du.stencil_span());
                dc.distinct_exprs = static_cast<int>(
                    std::min<int64_t>(1024, sat_mul_i64(span_u, dv.distinct_exprs)));
                continue;
            }

            if (du.kind == CoordKind::Affine && dv.kind == CoordKind::Affine) {
                const int64_t raw_num = static_cast<int64_t>(du.scale_num) * dv.scale_num;
                const int64_t raw_den = static_cast<int64_t>(du.scale_den) * dv.scale_den;
                const int64_t g = std::gcd(std::max<int64_t>(1, raw_num), std::max<int64_t>(1, raw_den));
                const int64_t red_num = raw_num / g;
                const int64_t red_den = raw_den / g;
                if (red_num <= 256 && red_den <= 256) {
                    dc.kind = CoordKind::Affine;
                    dc.var_ordinal = dv.var_ordinal;
                    dc.scale_num = static_cast<int>(red_num);
                    dc.scale_den = static_cast<int>(red_den);
                    const int64_t p1 = du.scale_num;
                    const int64_t q2 = dv.scale_den;
                    dc.min_offset = floor_div_i64(p1 * dv.min_offset + q2 * du.min_offset, g);
                    dc.max_offset = floor_div_i64(
                        p1 * dv.max_offset + q2 * du.max_offset + (q2 - 1) * std::max<int64_t>(0, p1 - 1), g);
                    dc.phase_period = std::min(
                        64, std::lcm(std::max(1, dv.phase_period), std::max(1, du.phase_period)));
                    continue;
                }
            }

            dc.kind = any_unbounded_gather ? CoordKind::UnboundedGather :
                      any_bounded_gather   ? CoordKind::BoundedGather :
                                             CoordKind::Monotone;
            dc.var_ordinal = dv.var_ordinal;
            continue;
        }

        dc.kind = any_unbounded_gather ? CoordKind::UnboundedGather :
                  any_bounded_gather   ? CoordKind::BoundedGather :
                                         CoordKind::Monotone;
        dc.var_dep_mask = mapped_mask;
        dc.depends_on_rvar = mapped_rvar;
    }

    return out;
}

bool AccessRelation::is_pointwise_identity() const {
    if (producer_dims != consumer_pure_dims) {
        return false;
    }
    for (int d = 0; d < producer_dims && d < static_cast<int>(dims.size()); ++d) {
        if (!dims[static_cast<size_t>(d)].is_identity_on(d)) {
            return false;
        }
    }
    return true;
}

bool AccessRelation::is_pure_spatial_affine(int spatial_dims) const {
    const int check_n = std::min({spatial_dims, producer_dims, static_cast<int>(dims.size())});
    if (check_n <= 0) {
        return false;
    }
    for (int d = 0; d < check_n; ++d) {
        const DimRelation &dr = dims[static_cast<size_t>(d)];
        if (dr.kind != CoordKind::Affine || dr.depends_on_rvar || dr.is_data_dependent()) {
            return false;
        }
    }
    return true;
}

bool AccessRelation::is_invariant_under_loop_mask(uint32_t inner_loops_mask) const {
    for (const DimRelation &dr : dims) {
        if (dr.is_data_dependent() || (dr.var_dep_mask & inner_loops_mask) != 0) {
            return false;
        }
    }
    return true;
}

bool AccessRelation::supports_sliding_along(int consumer_pure_dim) const {
    if (consumer_pure_dim < 0 || consumer_pure_dim >= consumer_pure_dims) {
        return false;
    }
    const uint32_t bit = (consumer_pure_dim < 32) ? (uint32_t{1} << consumer_pure_dim) : 0u;
    bool found_dim = false;
    for (const DimRelation &dr : dims) {
        if (dr.is_data_dependent()) {
            return false;
        }
        if ((dr.var_dep_mask & bit) != 0) {
            found_dim = true;
            if (dr.kind != CoordKind::Affine && dr.kind != CoordKind::Monotone) {
                return false;
            }
            if (dr.kind == CoordKind::Affine && dr.scale_den > 1) {
                return false;  // Upsampling repeats rows fractional-stepwise
            }
        }
    }
    return found_dim;
}

bool AccessRelation::binds_rvar_only_to_pure_dim() const {
    for (const DimRelation &dr : dims) {
        if (dr.depends_on_rvar && !dr.is_data_dependent()) {
            const uint32_t pure_mask =
                (consumer_pure_dims >= 32) ? ~uint32_t{0} : ((uint32_t{1} << consumer_pure_dims) - 1u);
            if ((dr.var_dep_mask & pure_mask) == 0) {
                return true;
            }
        }
    }
    return false;
}

int64_t AccessRelation::evaluated_points_per_consumer_point(
    const std::vector<int64_t> &prod_extents) const {
    int64_t pts = 1;
    for (size_t d = 0; d < dims.size(); ++d) {
        const DimRelation &dr = dims[d];
        const int64_t ext = (d < prod_extents.size()) ? std::max<int64_t>(1, prod_extents[d]) : 64;
        int64_t dim_pts = 1;
        switch (dr.kind) {
        case CoordKind::Invariant:
            dim_pts = 1;
            break;
        case CoordKind::Affine:
            dim_pts = std::min<int64_t>(ext, std::max<int64_t>(1, dr.stencil_span()));
            break;
        case CoordKind::Monotone:
            dim_pts = std::min<int64_t>(ext, std::max<int64_t>(1, call_site_count));
            break;
        case CoordKind::BoundedGather:
            dim_pts = std::min<int64_t>(
                ext, std::min<int64_t>(std::max<int64_t>(1, dr.stencil_span()),
                                       std::max<int64_t>(1, dr.distinct_exprs)));
            break;
        case CoordKind::UnboundedGather:
            dim_pts = std::min<int64_t>(ext, std::max<int64_t>(1, dr.distinct_exprs));
            break;
        }
        pts = sat_mul_i64(pts, dim_pts);
    }
    return pts;
}

AccessRelation analyze_call_access(
    const std::vector<std::string> &consumer_pure_vars,
    const std::vector<std::string> &consumer_rvars,
    const std::vector<Expr> &call_args,
    const std::vector<int64_t> &producer_extents,
    int max_let_nodes) {
    AccessRelation rel;
    rel.producer_dims = static_cast<int>(call_args.size());
    rel.consumer_pure_dims = static_cast<int>(consumer_pure_vars.size());
    rel.consumer_rvars = static_cast<int>(consumer_rvars.size());
    rel.call_site_count = 1;
    rel.dims.resize(call_args.size());

    std::map<std::string, int> var_to_ordinal;
    for (size_t i = 0; i < consumer_pure_vars.size(); ++i) {
        var_to_ordinal[consumer_pure_vars[i]] = static_cast<int>(i);
    }
    for (size_t i = 0; i < consumer_rvars.size(); ++i) {
        var_to_ordinal[consumer_rvars[i]] = static_cast<int>(consumer_pure_vars.size() + i);
    }

    for (size_t d = 0; d < call_args.size(); ++d) {
        const int64_t p_ext = (d < producer_extents.size()) ? producer_extents[d] : 0;
        rel.dims[d] = analyze_single_dim_relation(
            call_args[d], consumer_pure_vars, consumer_rvars, var_to_ordinal, p_ext, max_let_nodes);
    }
    return rel;
}

AccessRelation analyze_multi_site_access(
    const std::vector<std::string> &consumer_pure_vars,
    const std::vector<std::string> &consumer_rvars,
    const std::vector<std::vector<Expr>> &sites_args,
    const std::vector<int64_t> &producer_extents,
    int max_let_nodes) {
    if (sites_args.empty()) {
        return AccessRelation{};
    }
    AccessRelation merged = analyze_call_access(
        consumer_pure_vars, consumer_rvars, sites_args[0], producer_extents, max_let_nodes);
    for (size_t s = 1; s < sites_args.size(); ++s) {
        AccessRelation next = analyze_call_access(
            consumer_pure_vars, consumer_rvars, sites_args[s], producer_extents, max_let_nodes);
        merged = AccessRelation::unify(merged, next);
    }

    // Refine `distinct_exprs` by exact syntactic equality after simplification (`IREquality`).
    for (size_t d = 0; d < merged.dims.size(); ++d) {
        std::vector<Expr> distinct;
        for (const auto &sargs : sites_args) {
            if (d >= sargs.size() || !sargs[d].defined()) {
                continue;
            }
            Expr simp = simplify(unfold_small_lets(sargs[d], max_let_nodes));
            if (std::none_of(distinct.begin(), distinct.end(),
                             [&](const Expr &prev) { return equal(prev, simp); })) {
                distinct.push_back(std::move(simp));
            }
        }
        if (!distinct.empty()) {
            merged.dims[d].distinct_exprs = static_cast<int>(distinct.size());
        }
    }
    return merged;
}

StageAlgebra analyze_stage_definition(
    const std::string &func_name,
    const std::vector<std::string> &func_pure_args,
    const std::vector<int64_t> &pure_extent_estimates,
    const Definition &def,
    bool is_pure_stage,
    int max_let_nodes,
    int max_phase_period) {
    StageAlgebra alg;
    if (!def.defined()) {
        return alg;
    }

    // Extract active pure vars and RVars for this stage.
    std::vector<std::string> stage_pure_vars;
    std::vector<int64_t> stage_pure_exts;
    if (is_pure_stage) {
        stage_pure_vars = func_pure_args;
        stage_pure_exts = pure_extent_estimates;
    } else {
        for (size_t i = 0; i < def.args().size() && i < func_pure_args.size(); ++i) {
            const Variable *v = def.args()[i].as<Variable>();
            if (v && !v->param.defined() && !v->reduction_domain.defined() &&
                v->name == func_pure_args[i]) {
                stage_pure_vars.push_back(v->name);
                stage_pure_exts.push_back(
                    i < pure_extent_estimates.size() ? pure_extent_estimates[i] : 64);
            }
        }
    }
    std::set<std::string> pure_set(stage_pure_vars.begin(), stage_pure_vars.end());

    std::vector<std::string> stage_rvars;
    for (const ReductionVariable &rv : def.schedule().rvars()) {
        stage_rvars.push_back(rv.var);
    }
    std::set<std::string> rvar_set(stage_rvars.begin(), stage_rvars.end());

    // Canonicalize stage expressions once.
    std::vector<Expr> canon_vals;
    canon_vals.reserve(def.values().size());
    alg.ops.stores = static_cast<int64_t>(def.values().size());
    for (const Expr &v : def.values()) {
        if (v.defined() && v.type().bits() >= 8) {
            alg.ops.min_elem_bytes = std::min(alg.ops.min_elem_bytes, v.type().element_of().bytes());
        }
        canon_vals.push_back(canonicalize_for_algebra(v, max_let_nodes));
    }
    std::vector<Expr> canon_args;
    canon_args.reserve(def.args().size());
    for (const Expr &a : def.args()) {
        canon_args.push_back(canonicalize_for_algebra(a, max_let_nodes));
    }
    Expr canon_pred = def.predicate().defined() ?
                          canonicalize_for_algebra(def.predicate(), max_let_nodes) :
                          Expr();

    std::unordered_set<const IRNode *> visited_lets;
    for (const Expr &cv : canon_vals) {
        accumulate_op_spectrum(cv, alg.ops, visited_lets);
    }
    for (const Expr &ca : canon_args) {
        accumulate_op_spectrum(ca, alg.ops, visited_lets);
    }
    if (canon_pred.defined()) {
        accumulate_op_spectrum(canon_pred, alg.ops, visited_lets);
    }

    // Collect call sites across RHS + LHS + predicate.
    std::vector<SimpleCallSite> calls;
    for (const Expr &cv : canon_vals) {
        collect_calls(cv, calls);
    }
    for (const Expr &ca : canon_args) {
        collect_calls(ca, calls);
    }
    if (canon_pred.defined()) {
        collect_calls(canon_pred, calls);
    }

    // 1. Branch folding & identity-image wrapper traits.
    alg.branch_folding.phase_periods_per_dim.assign(func_pure_args.size(), 1);
    for (size_t d = 0; d < func_pure_args.size(); ++d) {
        int p = 1;
        for (const Expr &cv : canon_vals) {
            p = std::min(max_phase_period,
                         std::lcm(p, extract_var_phase_period(cv, func_pure_args[d], max_phase_period)));
        }
        if (canon_pred.defined()) {
            p = std::min(max_phase_period,
                         std::lcm(p, extract_var_phase_period(canon_pred, func_pure_args[d], max_phase_period)));
        }
        alg.branch_folding.phase_periods_per_dim[d] = p;
    }

    if (is_pure_stage && (!def.predicate().defined() || is_const_one(def.predicate())) &&
        def.values().size() == 1 && def.values()[0].defined()) {
        if (const Call *ic = def.values()[0].as<Call>()) {
            if (ic->call_type == Call::Image && ic->args.size() == func_pure_args.size()) {
                bool identity = true;
                for (size_t d = 0; d < ic->args.size(); ++d) {
                    const Variable *va = ic->args[d].as<Variable>();
                    if (!va || va->name != func_pure_args[d]) {
                        identity = false;
                        break;
                    }
                }
                alg.branch_folding.is_identity_image_wrapper = identity;
            }
        }
    }

    if (is_pure_stage && !pure_set.empty()) {
        bool clamp_found = false;
        for (const Expr &cv : canon_vals) {
            if (!cv.defined() || clamp_found) {
                break;
            }
            visit_with(
                cv,
                [&](auto *self, const Select *op) {
                    if (expr_uses_any(op->condition, pure_set)) {
                        clamp_found = true;
                        return;
                    }
                    self->visit_base(op);
                },
                [&](auto *self, const Call *op) {
                    if (op->call_type == Call::Image || op->call_type == Call::Halide) {
                        for (const Expr &a : op->args) {
                            if ((a.as<Min>() || a.as<Max>() || a.as<Select>()) &&
                                expr_uses_any(a, pure_set)) {
                                clamp_found = true;
                                return;
                            }
                        }
                    }
                    self->visit_base(op);
                });
        }
        alg.branch_folding.is_pure_boundary_clamp = clamp_found;
    }

    if (is_pure_stage) {
        bool saw_select_or_mux = false;
        bool saw_arith = false;
        for (const Expr &raw_v : def.values()) {
            if (!raw_v.defined()) {
                continue;
            }
            visit_with(
                raw_v,
                [&](auto *self, const Call *op) {
                    if (op->is_intrinsic(Call::mux)) {
                        saw_select_or_mux = true;
                    }
                    self->visit_base(op);
                },
                [&](auto *self, const auto *op) {
                    if (op->node_type == IRNodeType::Select) {
                        saw_select_or_mux = true;
                    } else if (op->node_type == IRNodeType::Add ||
                               op->node_type == IRNodeType::Sub ||
                               op->node_type == IRNodeType::Mul ||
                               op->node_type == IRNodeType::Div ||
                               op->node_type == IRNodeType::Mod) {
                        saw_arith = true;
                    }
                    self->visit_base(op);
                });
        }
        alg.branch_folding.has_select_or_mux = saw_select_or_mux;
        alg.branch_folding.is_pure_select_mux_only = saw_select_or_mux && !saw_arith;
        return alg;
    }

    // 2. Update stage: sequential self-dependencies (Scan) & scatter LHS traits.
    bool has_seq_self_dep = false;
    for (const SimpleCallSite &cs : calls) {
        if (cs.call_type == Call::Halide && cs.name == func_name) {
            const size_t n_cmp = std::min(canon_args.size(), cs.args.size());
            for (size_t d = 0; d < n_cmp; ++d) {
                Expr diff = simplify(cs.args[d] - canon_args[d]);
                if (!is_const_zero(diff) &&
                    (expr_uses_any(canon_args[d], rvar_set) || expr_uses_any(cs.args[d], rvar_set))) {
                    has_seq_self_dep = true;
                    break;
                }
            }
        }
    }

    bool any_impure_rvar = false;
    for (const Dim &d : def.schedule().dims()) {
        if (d.dim_type == DimType::ImpureRVar) {
            any_impure_rvar = true;
            break;
        }
    }

    std::vector<int> pure_lhs_dims;
    std::vector<int> scattered_lhs_dims;
    Scope<int> empty_scope;
    for (size_t d = 0; d < canon_args.size(); ++d) {
        const Variable *v = canon_args[d].as<Variable>();
        const bool matching_pure =
            (v && !v->param.defined() && !v->reduction_domain.defined() &&
             d < func_pure_args.size() && v->name == func_pure_args[d]);
        if (matching_pure) {
            pure_lhs_dims.push_back(static_cast<int>(d));
            continue;
        }
        if (is_const(canon_args[d])) {
            continue;
        }
        if (expr_contains_data_load(canon_args[d], empty_scope) ||
            (!has_seq_self_dep && any_impure_rvar && expr_uses_any(canon_args[d], rvar_set))) {
            scattered_lhs_dims.push_back(static_cast<int>(d));
        }
    }

    AssociativeOp assoc = !stage_rvars.empty() ?
                              prove_associativity(func_name, def.args(), def.values()) :
                              AssociativeOp{};

    if (!scattered_lhs_dims.empty()) {
        ScatterTrait sc;
        sc.pure_tileable_dims = std::move(pure_lhs_dims);
        sc.scattered_dims = std::move(scattered_lhs_dims);
        sc.associative = assoc.associative();
        sc.commutative = assoc.commutative();
        alg.scatter = std::move(sc);
    }

    if (has_seq_self_dep) {
        ScanTrait st;
        for (size_t ri = 0; ri < stage_rvars.size(); ++ri) {
            st.serial_rvar_indices.push_back(static_cast<int>(ri));
        }
        for (size_t pi = 0; pi < stage_pure_vars.size(); ++pi) {
            st.parallel_lane_pure_dims.push_back(static_cast<int>(pi));
        }
        alg.scan = std::move(st);
    }

    // RVar mux / Select constant-folding fanout & pure-invariant RVar control.
    if (!rvar_set.empty()) {
        const std::set<std::string> stride1_set =
            !stage_pure_vars.empty() ? std::set<std::string>{stage_pure_vars[0]} : std::set<std::string>{};
        int max_fanout = 1;
        auto count_sel_chain = [&](auto &self_fn, const Expr &cur) -> int {
            const Select *sel = cur.as<Select>();
            if (!sel || !expr_uses_any(sel->condition, rvar_set) ||
                expr_uses_any(sel->condition, pure_set)) {
                return 1;
            }
            return self_fn(self_fn, sel->true_value) + self_fn(self_fn, sel->false_value);
        };
        for (const Expr &cv : canon_vals) {
            visit_with(
                cv,
                [&](auto *self, const Select *op) {
                    max_fanout = std::max(max_fanout, std::min(16, count_sel_chain(count_sel_chain, Expr(op))));
                    if (!stride1_set.empty() && expr_uses_any(op->condition, rvar_set) &&
                        !expr_uses_any(op->condition, stride1_set)) {
                        alg.branch_folding.has_pure_invariant_rvar_control = true;
                    }
                    self->visit_base(op);
                },
                [&](auto *self, const Call *op) {
                    if (op->is_intrinsic(Call::mux) && op->args.size() >= 3 &&
                        expr_uses_any(op->args[0], rvar_set)) {
                        if (!expr_uses_any(op->args[0], pure_set)) {
                            max_fanout = std::max(
                                max_fanout, std::min(16, static_cast<int>(op->args.size()) - 1));
                        }
                        if (!stride1_set.empty() && !expr_uses_any(op->args[0], stride1_set)) {
                            alg.branch_folding.has_pure_invariant_rvar_control = true;
                        }
                    }
                    self->visit_base(op);
                });
        }
        if (canon_pred.defined() && !is_const_one(canon_pred) && expr_uses_any(canon_pred, rvar_set)) {
            if (!expr_uses_any(canon_pred, pure_set)) {
                max_fanout = std::max(max_fanout, 2);
            }
            if (!stride1_set.empty() && !expr_uses_any(canon_pred, stride1_set)) {
                alg.branch_folding.has_pure_invariant_rvar_control = true;
            }
        }
        alg.branch_folding.rvar_mux_fanout = max_fanout;
    }

    // 3. Associative Contraction & Operand-vs-Pure-Axis Reuse Matrix.
    if (!stage_rvars.empty() && !has_seq_self_dep && !alg.scatter.has_value() && assoc.associative()) {
        ContractionTrait ct;
        ct.associative = true;
        ct.commutative = assoc.commutative();
        ct.op = classify_associative_op_kind(assoc);
        ct.acc_type = !canon_vals.empty() && canon_vals[0].defined() ?
                          canon_vals[0].type().element_of() :
                          Float(32);
        ct.lhs_type = ct.acc_type;
        ct.rhs_type = ct.acc_type;

        if (ct.op == AssocOpKind::Sum) {
            for (const Expr &cv : canon_vals) {
                if (match_bilinear_product_operands(cv, rvar_set, ct.lhs_type, ct.rhs_type)) {
                    ct.is_bilinear_mma = true;
                    break;
                }
            }
        }

        // Build operand-vs-pure-dim incidence matrix over distinct non-self RVar-indexed operands.
        std::map<std::string, AccessRelation> rvar_operand_rels;
        for (const SimpleCallSite &cs : calls) {
            if (cs.call_type == Call::Halide && cs.name == func_name) {
                continue;
            }
            bool uses_rvar = false;
            for (const Expr &a : cs.args) {
                if (expr_uses_any(a, rvar_set)) {
                    uses_rvar = true;
                    break;
                }
            }
            if (!uses_rvar) {
                continue;
            }
            const std::string key = (cs.call_type == Call::Halide ? "F:" : "I:") + cs.name;
            AccessRelation site_rel = analyze_call_access(stage_pure_vars, stage_rvars, cs.args, {}, max_let_nodes);
            auto it = rvar_operand_rels.find(key);
            if (it == rvar_operand_rels.end()) {
                rvar_operand_rels.emplace(key, std::move(site_rel));
            } else {
                it->second = AccessRelation::unify(it->second, site_rel);
            }
        }

        const int n_pure = static_cast<int>(stage_pure_vars.size());
        std::vector<int> coalesced_cnt(static_cast<size_t>(n_pure), 0);
        std::vector<int> broadcast_cnt(static_cast<size_t>(n_pure), 0);

        for (const auto &[_, orel] : rvar_operand_rels) {
            std::vector<OperandDimRole> roles(static_cast<size_t>(n_pure), OperandDimRole::Broadcast);
            for (int d = 0; d < n_pure; ++d) {
                const uint32_t bit = (d < 32) ? (uint32_t{1} << d) : 0u;
                bool any_dep = false;
                bool any_gather = false;
                for (const DimRelation &dr : orel.dims) {
                    if ((dr.var_dep_mask & bit) != 0) {
                        any_dep = true;
                        any_gather = any_gather || dr.is_data_dependent();
                    }
                }
                if (!any_dep) {
                    roles[static_cast<size_t>(d)] = OperandDimRole::Broadcast;
                    ++broadcast_cnt[static_cast<size_t>(d)];
                } else if (any_gather) {
                    roles[static_cast<size_t>(d)] = OperandDimRole::Gathered;
                } else if (!orel.dims.empty() && orel.dims[0].kind == CoordKind::Affine &&
                           orel.dims[0].var_ordinal == d &&
                           orel.dims[0].scale_num == 1 && orel.dims[0].scale_den == 1) {
                    roles[static_cast<size_t>(d)] = OperandDimRole::Coalesced;
                    ++coalesced_cnt[static_cast<size_t>(d)];
                } else {
                    roles[static_cast<size_t>(d)] = OperandDimRole::AffineOrStencil;
                }
            }
            ct.operand_roles.push_back(std::move(roles));
        }

        if (rvar_operand_rels.size() >= 2) {
            int best_lane = -1;
            int best_score = -1;
            for (int d = 0; d < n_pure; ++d) {
                const int64_t ext = (d < static_cast<int>(stage_pure_exts.size())) ? stage_pure_exts[d] : 64;
                if (ext < 8) {
                    continue;
                }
                if (coalesced_cnt[static_cast<size_t>(d)] >= 1 &&
                    broadcast_cnt[static_cast<size_t>(d)] >= 1) {
                    const int score = 2 * coalesced_cnt[static_cast<size_t>(d)] +
                                      broadcast_cnt[static_cast<size_t>(d)];
                    if (score > best_score) {
                        best_score = score;
                        best_lane = d;
                    }
                }
            }
            ct.preferred_lane_dim = best_lane;
            if (best_lane >= 0) {
                std::vector<std::pair<int64_t, int>> partners;
                for (int d = 0; d < n_pure; ++d) {
                    const int64_t ext = (d < static_cast<int>(stage_pure_exts.size())) ? stage_pure_exts[d] : 64;
                    if (d == best_lane || ext < 2 || broadcast_cnt[static_cast<size_t>(d)] < 1) {
                        continue;
                    }
                    const int64_t key = static_cast<int64_t>(broadcast_cnt[static_cast<size_t>(d)]) * 1024 +
                                        std::min<int64_t>(ext, 512);
                    partners.emplace_back(key, d);
                }
                std::stable_sort(partners.begin(), partners.end(),
                                 [](const auto &a, const auto &b) { return a.first > b.first; });
                for (const auto &[_, d] : partners) {
                    ct.broadcast_partner_dims.push_back(d);
                }
            }
        }

        alg.contraction = std::move(ct);
    }

    return alg;
}

StageAlgebra analyze_pure_expr(const std::vector<Var> &pure_vars, const Expr &value) {
    Func f("pgas_alg_pure");
    f(pure_vars) = value;
    std::vector<std::string> names;
    std::vector<int64_t> exts;
    for (const Var &v : pure_vars) {
        names.push_back(v.name());
        exts.push_back(64);
    }
    return analyze_stage_definition(
        f.name(), names, exts, f.function().definition(), /*is_pure_stage=*/true);
}

StageAlgebra analyze_reduction_expr(const std::vector<Var> &pure_vars,
                                    const RDom &rdom,
                                    const Expr &rhs_update_term,
                                    AssocOpKind update_op) {
    Func f("pgas_alg_red");
    Type t = rhs_update_term.defined() ? rhs_update_term.type() : Float(32);
    f(pure_vars) = cast(t, 0);
    switch (update_op) {
    case AssocOpKind::Prod:
        f(pure_vars) = f(pure_vars) * rhs_update_term;
        break;
    case AssocOpKind::Min:
        f(pure_vars) = min(f(pure_vars), rhs_update_term);
        break;
    case AssocOpKind::Max:
        f(pure_vars) = max(f(pure_vars), rhs_update_term);
        break;
    case AssocOpKind::None:
    case AssocOpKind::Sum:
    case AssocOpKind::Other:
    default:
        f(pure_vars) += rhs_update_term;
        break;
    }
    (void)rdom;
    std::vector<std::string> names;
    std::vector<int64_t> exts;
    for (const Var &v : pure_vars) {
        names.push_back(v.name());
        exts.push_back(64);
    }
    return analyze_stage_definition(
        f.name(), names, exts, f.function().updates()[0], /*is_pure_stage=*/false);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
