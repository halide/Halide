#include "Analyzer.h"

#include "Fusion.h"
#include "RecomputeOrStore.h"

#include "ASLog.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr int64_t kMaxSaneDimExtent = (int64_t(1) << 24);
constexpr int64_t kMaxScopeI32 = (int64_t(1) << 29);

int64_t saturating_mul_i64(int64_t a, int64_t b) {
    if (a <= 0 || b <= 0) {
        return 0;
    }
    constexpr int64_t kMax = std::numeric_limits<int64_t>::max() / 2;
    if (a > kMax / b) {
        return kMax;
    }
    return a * b;
}

Expr clamp_i32_expr(int64_t v) {
    int64_t c = std::clamp(v, -kMaxScopeI32, kMaxScopeI32);
    return Expr(static_cast<int32_t>(c));
}

std::optional<int64_t> try_eval_const_i64(const Expr &e) {
    if (!e.defined()) {
        return std::nullopt;
    }
    Expr s = simplify(e);
    if (auto ci = as_const_int(s)) {
        return *ci;
    }
    if (auto cu = as_const_uint(s)) {
        uint64_t max_i64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        return static_cast<int64_t>(std::min(*cu, max_i64));
    }
    return std::nullopt;
}

std::optional<int64_t> try_eval_estimated_i64(const Expr &e,
                                              const Scope<Interval> &scope,
                                              bool take_upper) {
    if (!e.defined()) {
        return std::nullopt;
    }
    Expr s = simplify(substitute_var_estimates(e));
    if (auto v = try_eval_const_i64(s)) {
        return v;
    }
    Interval iv = bounds_of_expr_in_scope(s, scope);
    Expr target_bound = take_upper ? iv.max : iv.min;
    if (!target_bound.defined()) {
        return std::nullopt;
    }
    return try_eval_const_i64(substitute_var_estimates(target_bound));
}

bool is_channel_dim_name(const std::string &var) {
    return var == "c" || var == "channel" || var == "channels" || var == "ch" || var == "rgb";
}

int64_t default_extent_for_dim(const std::string &var,
                               int dim_idx,
                               int total_dims,
                               const FuncGraphTuningConfig &dtune) {
    if (var == "rgba") {
        return 4;
    }
    if (is_channel_dim_name(var)) {
        return (std::max)(1, dtune.default_channel_extent);
    }
    if ((var == "n" || var == "b" || var == "batch") && dim_idx >= 2) {
        return (std::max)(1, dtune.default_batch_extent);
    }
    if (total_dims == 3 && dim_idx == 2) {
        return (std::max)(1, dtune.default_channel_extent);
    }
    if (total_dims >= 4 && dim_idx >= 2) {
        return (std::max)(1, dtune.default_high_dim_extent);
    }
    return (std::max)(1, dtune.default_spatial_extent);
}

Interval make_scalar_param_interval(const Parameter &p) {
    Type t = p.type();
    Expr val;
    if (p.has_scalar_value()) {
        val = p.scalar_expr();
    } else if (p.estimate().defined()) {
        val = p.estimate();
    } else if (p.default_value().defined()) {
        val = p.default_value();
    } else if (p.min_value().defined()) {
        val = p.min_value();
    } else if (t.is_float()) {
        val = cast(t, 0.5f);
    } else {
        val = make_one(t);
    }
    val = simplify(cast(t, val));
    return Interval(val, val);
}

Scope<Interval> build_parameter_scope(const std::vector<Function> &outputs,
                                      const std::vector<Stmt> &requirements,
                                      const FuncGraphTuningConfig &dtune) {
    Scope<Interval> scope;
    Stmt req_stmt = requirements.empty() ? Stmt() : Block::make(requirements);
    std::vector<InferredArgument> inferred = Halide::Internal::infer_arguments(req_stmt, outputs);

    for (const InferredArgument &ia : inferred) {
        if (ia.arg.name == "__user_context") {
            continue;
        }
        if (ia.param.defined()) {
            const Parameter &p = ia.param;
            if (!p.is_buffer()) {
                scope.push(p.name(), make_scalar_param_interval(p));
            } else {
                int dims = p.dimensions();
                Buffer<> bound = p.buffer();
                for (int d = 0; d < dims; ++d) {
                    int64_t min_v = 0;
                    int64_t ext_v = (d == 2 && dims == 3) ?
                                        (std::max)(1, dtune.default_channel_extent) :
                                        (std::max)(1, dtune.default_spatial_extent);
                    if (bound.defined()) {
                        min_v = bound.dim(d).min();
                        ext_v = bound.dim(d).extent();
                    } else {
                        if (auto cm = try_eval_estimated_i64(p.min_constraint(d), scope, false)) {
                            min_v = *cm;
                        } else if (auto em = try_eval_estimated_i64(p.min_constraint_estimate(d), scope, false)) {
                            min_v = *em;
                        }
                        if (auto ce = try_eval_estimated_i64(p.extent_constraint(d), scope, true)) {
                            ext_v = std::max<int64_t>(1, *ce);
                        } else if (auto ee = try_eval_estimated_i64(p.extent_constraint_estimate(d), scope, true)) {
                            ext_v = std::max<int64_t>(1, *ee);
                        }
                    }
                    Expr min_e = clamp_i32_expr(min_v);
                    Expr ext_e = clamp_i32_expr(std::max<int64_t>(1, ext_v));
                    scope.push(p.name() + ".min." + std::to_string(d), Interval(min_e, min_e));
                    scope.push(p.name() + ".extent." + std::to_string(d), Interval(ext_e, ext_e));
                }
            }
        } else if (ia.buffer.defined()) {
            const Buffer<> &b = ia.buffer;
            for (int d = 0; d < b.dimensions(); ++d) {
                Expr min_e = clamp_i32_expr(b.dim(d).min());
                Expr ext_e = clamp_i32_expr(std::max<int>(1, b.dim(d).extent()));
                scope.push(b.name() + ".min." + std::to_string(d), Interval(min_e, min_e));
                scope.push(b.name() + ".extent." + std::to_string(d), Interval(ext_e, ext_e));
            }
        }
    }
    return scope;
}

FuncValueBounds build_safe_func_value_bounds(const std::vector<std::string> &order,
                                             const std::map<std::string, Function> &env,
                                             int max_dag_nodes) {
    if (static_cast<int>(order.size()) <= max_dag_nodes) {
        return compute_function_value_bounds(order, env);
    }
    FuncValueBounds fb;
    for (const std::string &fname : order) {
        auto it = env.find(fname);
        if (it == env.end()) {
            continue;
        }
        const Function &f = it->second;
        const auto &types = f.output_types();
        for (size_t t_idx = 0; t_idx < types.size(); ++t_idx) {
            Type t = types[t_idx];
            if ((t.is_int() || t.is_uint()) && t.bits() <= 16) {
                fb[{f.name(), static_cast<int>(t_idx)}] = Interval(t.min(), t.max());
            }
        }
    }
    return fb;
}

void merge_box_map(std::map<std::string, Box> &dst, const std::map<std::string, Box> &src) {
    for (const auto &kv : src) {
        auto it = dst.find(kv.first);
        if (it == dst.end()) {
            dst.emplace(kv.first, kv.second);
        } else {
            merge_boxes(it->second, kv.second);
        }
    }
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

Expr unfold_small_lets(const Expr &e,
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
                return unfold_small_lets(op->body, next_env, max_let_nodes);
            }
            return Let::make(op->name, new_val, self->mutate(op->body));
        },
        [&](auto *, const Variable *op) -> Expr {
            auto it = let_env.find(op->name);
            if (it != let_env.end()) {
                return it->second;
            }
            return op;
        });
}

Expr unfold_small_lets(const Expr &e, int max_let_nodes = 32) {
    std::map<std::string, Expr> empty_env;
    return unfold_small_lets(e, empty_env, max_let_nodes);
}

bool expr_has_data_load(const Expr &e, Scope<int> &let_load_scope) {
    if (!e.defined()) {
        return false;
    }
    bool found = false;
    visit_with(
        e,
        [&](auto *, const Let *op) {
            bool val_has = expr_has_data_load(op->value, let_load_scope);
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

void collect_free_vars(const Expr &e,
                       const std::set<std::string> &candidate_vars,
                       std::set<std::string> &out) {
    if (!e.defined()) {
        return;
    }
    visit_with(e, [&](auto *self, const Variable *op) {
        if (candidate_vars.count(op->name) > 0) {
            out.insert(op->name);
        }
        self->visit_base(op);
    });
}

bool is_transcendental_call_name(const std::string &name) {
    static const char *const kPrefixes[] = {
        "sin_", "cos_", "tan_", "asin_", "acos_", "atan_",
        "atan2_", "sinh_", "cosh_", "tanh_", "asinh_", "acosh_",
        "atanh_", "exp_", "log_", "pow_", "sqrt_", "rsqrt_",
        "hypot_", "erf_", "fast_exp", "fast_log", "fast_pow", "fast_sin",
        "fast_cos", "halide_exp", "halide_log"};
    for (const char *prefix : kPrefixes) {
        if (starts_with(name, prefix) || name == prefix) {
            return true;
        }
    }
    return false;
}

void classify_alu_op(Type t, int64_t count, OpCounts &ops) {
    if (t.bits() > 1 && t.bits() <= 16) {
        ops.narrow_ops += count;
    } else if (t.is_float()) {
        ops.float_ops += count;
    } else {
        ops.int_ops += count;
    }
}

void count_expr_ops(const Expr &e, OpCounts &ops, std::unordered_set<const IRNode *> &visited_lets) {
    if (!e.defined()) {
        return;
    }
    visit_with(
        e,
        [&](auto *self, const Let *op) {
            if (visited_lets.insert(op).second) {
                self->visit_base(op);
            }
        },
        [&](auto *self, const Add *op) {
            classify_alu_op(op->type, 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Sub *op) {
            classify_alu_op(op->type, 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Mul *op) {
            classify_alu_op(op->type, 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Div *op) {
            classify_alu_op(op->type, 2, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Mod *op) {
            classify_alu_op(op->type, 2, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Min *op) {
            classify_alu_op(op->type, 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Max *op) {
            classify_alu_op(op->type, 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const EQ *op) {
            classify_alu_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const NE *op) {
            classify_alu_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const LT *op) {
            classify_alu_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const LE *op) {
            classify_alu_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const GT *op) {
            classify_alu_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const GE *op) {
            classify_alu_op(op->a.type(), 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const And *op) {
            ops.int_ops += 1;
            self->visit_base(op);
        },
        [&](auto *self, const Or *op) {
            ops.int_ops += 1;
            self->visit_base(op);
        },
        [&](auto *self, const Not *op) {
            ops.int_ops += 1;
            self->visit_base(op);
        },
        [&](auto *self, const Select *op) {
            classify_alu_op(op->type, 1, ops);
            self->visit_base(op);
        },
        [&](auto *self, const Cast *op) {
            if (!op->is_reinterpret()) {
                if ((op->type.bits() > 1 && op->type.bits() <= 16) ||
                    (op->value.type().bits() > 1 && op->value.type().bits() <= 16)) {
                    ops.narrow_ops += 1;
                } else if (op->type.is_float() || op->value.type().is_float()) {
                    ops.float_ops += 1;
                } else {
                    ops.int_ops += 1;
                }
            }
            self->visit_base(op);
        },
        [&](auto *self, const Load *op) {
            ops.loads += 1;
            self->visit_base(op);
        },
        [&](auto *self, const Call *op) {
            if (op->call_type == Call::Halide || op->call_type == Call::Image) {
                ops.loads += 1;
            } else if (op->call_type == Call::PureExtern ||
                       op->call_type == Call::Extern ||
                       op->call_type == Call::ExternCPlusPlus) {
                if (is_transcendental_call_name(op->name)) {
                    ops.transcendental_ops += 1;
                } else {
                    classify_alu_op(op->type, 2, ops);
                }
            } else if (!op->is_intrinsic(Call::likely) &&
                       !op->is_intrinsic(Call::likely_if_innermost) &&
                       !op->is_intrinsic(Call::promise_clamped) &&
                       !op->is_intrinsic(Call::return_second)) {
                classify_alu_op(op->type, 1, ops);
            }
            self->visit_base(op);
        });
}

struct LinearCoordPattern {
    bool matched = false;
    std::string pure_var;
    int mul_factor = 1;
    int div_factor = 1;
    int64_t const_offset = 0;
};

LinearCoordPattern match_linear_coord(const Expr &raw_expr,
                                      const std::set<std::string> &pure_var_set) {
    LinearCoordPattern pat;
    if (!raw_expr.defined()) {
        return pat;
    }
    Expr e = simplify(raw_expr);
    int64_t offset = 0;
    if (const Add *add = e.as<Add>()) {
        if (auto c = as_const_int(add->b)) {
            offset = *c;
            e = add->a;
        } else if (auto c2 = as_const_int(add->a)) {
            offset = *c2;
            e = add->b;
        }
    } else if (const Sub *sub = e.as<Sub>()) {
        if (auto c = as_const_int(sub->b)) {
            offset = -(*c);
            e = sub->a;
        }
    }

    if (const Variable *v = e.as<Variable>()) {
        if (pure_var_set.count(v->name) > 0) {
            pat.matched = true;
            pat.pure_var = v->name;
            pat.const_offset = offset;
            return pat;
        }
    } else if (const Mul *mul = e.as<Mul>()) {
        const Variable *v = mul->a.as<Variable>();
        auto c = as_const_int(mul->b);
        if (!v || !c) {
            v = mul->b.as<Variable>();
            c = as_const_int(mul->a);
        }
        if (v && c && *c >= 2 && *c <= 64 && pure_var_set.count(v->name) > 0) {
            pat.matched = true;
            pat.pure_var = v->name;
            pat.mul_factor = static_cast<int>(*c);
            pat.const_offset = offset;
            return pat;
        }
    } else if (const Div *div = e.as<Div>()) {
        const Variable *v = div->a.as<Variable>();
        auto c = as_const_int(div->b);
        if (v && c && *c >= 2 && *c <= 64 && pure_var_set.count(v->name) > 0) {
            pat.matched = true;
            pat.pure_var = v->name;
            pat.div_factor = static_cast<int>(*c);
            pat.const_offset = offset;
            return pat;
        }
    } else if (const Call *call = e.as<Call>()) {
        if (call->is_intrinsic(Call::shift_left) && call->args.size() == 2) {
            const Variable *v = call->args[0].as<Variable>();
            auto shift = as_const_int(call->args[1]);
            if (v && shift && *shift >= 1 && *shift <= 6 && pure_var_set.count(v->name) > 0) {
                pat.matched = true;
                pat.pure_var = v->name;
                pat.mul_factor = 1 << static_cast<int>(*shift);
                pat.const_offset = offset;
                return pat;
            }
        } else if (call->is_intrinsic(Call::shift_right) && call->args.size() == 2) {
            const Variable *v = call->args[0].as<Variable>();
            auto shift = as_const_int(call->args[1]);
            if (v && shift && *shift >= 1 && *shift <= 6 && pure_var_set.count(v->name) > 0) {
                pat.matched = true;
                pat.pure_var = v->name;
                pat.div_factor = 1 << static_cast<int>(*shift);
                pat.const_offset = offset;
                return pat;
            }
        }
    }
    return pat;
}

struct CollectedCallSite {
    std::string target_name;
    Call::CallType call_type = Call::Halide;
    Type value_type = Float(32);
    std::vector<Expr> unfolded_args;
    std::vector<bool> arg_has_load;  // Per arg: the index is computed from loaded data.
    bool any_arg_has_load = false;
};

void collect_stage_calls(const Expr &root_expr,
                         std::vector<CollectedCallSite> &sites,
                         int max_let_nodes) {
    if (!root_expr.defined()) {
        return;
    }
    Expr unfolded = unfold_small_lets(root_expr, max_let_nodes);
    Scope<int> let_load_scope;

    struct CallCollector : public IRGraphVisitor {
        Scope<int> &let_load_scope;
        std::vector<CollectedCallSite> &sites;

        CallCollector(Scope<int> &s, std::vector<CollectedCallSite> &out)
            : let_load_scope(s), sites(out) {
        }

        using IRGraphVisitor::visit;

        void visit(const Let *op) override {
            bool val_has = expr_has_data_load(op->value, let_load_scope);
            include(op->value);
            ScopedBinding<int> bind(let_load_scope, op->name, val_has ? 1 : 0);
            include(op->body);
        }

        void visit(const Call *op) override {
            for (const Expr &a : op->args) {
                include(a);
            }
            if (op->call_type == Call::Halide || op->call_type == Call::Image) {
                CollectedCallSite site;
                if (op->call_type == Call::Halide && op->func.defined()) {
                    site.target_name = Function(op->func).name();
                } else {
                    site.target_name = op->name;
                }
                site.call_type = op->call_type;
                site.value_type = op->type.element_of();
                site.unfolded_args = op->args;
                for (const Expr &a : op->args) {
                    const bool has_load = expr_has_data_load(a, let_load_scope);
                    site.arg_has_load.push_back(has_load);
                    site.any_arg_has_load = site.any_arg_has_load || has_load;
                }
                sites.push_back(std::move(site));
            }
        }
    } collector(let_load_scope, sites);

    collector(unfolded);
}

// Per producer dim of one edge: whether any call site indexes it with loaded data, and how many
// distinct index expressions the call sites use (the values read per consumer point on a
// data-dependent dim, e.g. 2 for `f(x, y, k)` and `f(x, y, k + 1)` with `k` loaded).
void record_gather_dims(const std::vector<const CollectedCallSite *> &sites, int pdims, EdgeFootprint &ef) {
    ef.data_dependent_dims.assign((std::max)(0, pdims), false);
    ef.distinct_index_exprs_per_dim.assign((std::max)(0, pdims), 0);
    for (int pd = 0; pd < pdims; ++pd) {
        std::vector<Expr> distinct;
        for (const CollectedCallSite *cs : sites) {
            if (pd >= static_cast<int>(cs->unfolded_args.size())) {
                continue;
            }
            if (pd < static_cast<int>(cs->arg_has_load.size()) && cs->arg_has_load[pd]) {
                ef.data_dependent_dims[pd] = true;
            }
            const Expr a = simplify(cs->unfolded_args[pd]);
            if (std::none_of(distinct.begin(), distinct.end(),
                             [&](const Expr &e) { return equal(e, a); })) {
                distinct.push_back(a);
            }
        }
        ef.distinct_index_exprs_per_dim[pd] = static_cast<int>(distinct.size());
    }
}

// Law 3 (Constant-Folding Unroll Law) — `RVar`-Controlled `Select` / `mux` Branch Factor Detector.
// Approach: Counts the maximum branch fanout $M \ge 2$ of nested `Select` chains (`mux(r, {b_0, ..., b_{M-1}})`)
//   or `RDom::where` predicates controlled solely by `rvar_set` (independent of `pure_var_set`).
// Key Points:
//   - Unrolling a constant `RVar` over an $M$-way `mux` or `RDom::where(r == k)` folds away $M - 1$
//     inactive branches per iteration via Halide's `Simplify`, dividing effective unrolled AST size by $M$.
int detect_rvar_mux_branch_factor(const Definition &def,
                                  const std::set<std::string> &rvar_set,
                                  const std::set<std::string> &pure_var_set,
                                  int max_let_nodes) {
    if (rvar_set.empty()) {
        return 1;
    }
    int max_branches = 1;
    std::set<std::string> rvar_derived = rvar_set;
    auto count_chain = [&](auto &self_fn, Expr cur) -> int {
        while (const Let *lt = cur.as<Let>()) {
            if (expr_uses_any_var(lt->value, rvar_derived) &&
                !expr_uses_any_var(lt->value, pure_var_set)) {
                rvar_derived.insert(lt->name);
            }
            cur = lt->body;
        }
        const Select *sel = cur.as<Select>();
        if (!sel) {
            return 1;
        }
        if (!expr_uses_any_var(sel->condition, rvar_derived) ||
            expr_uses_any_var(sel->condition, pure_var_set)) {
            return 1;
        }
        return self_fn(self_fn, sel->true_value) + self_fn(self_fn, sel->false_value);
    };
    for (const Expr &raw_v : def.values()) {
        if (!raw_v.defined()) {
            continue;
        }
        Expr unfolded = unfold_small_lets(raw_v, max_let_nodes);
        std::unordered_set<const IRNode *> seen;
        visit_with(
            unfolded,
            [&](auto *self, const Let *op) {
                if (!seen.insert(op).second) {
                    return;
                }
                if (expr_uses_any_var(op->value, rvar_derived) &&
                    !expr_uses_any_var(op->value, pure_var_set)) {
                    rvar_derived.insert(op->name);
                }
                self->visit_base(op);
            },
            [&](auto *self, const Select *op) {
                if (!seen.insert(op).second) {
                    return;
                }
                const int chain = count_chain(count_chain, Expr(op));
                if (chain > max_branches) {
                    max_branches = (std::min)(16, chain);
                }
                self->visit_base(op);
            },
            [&](auto *self, const Call *op) {
                if (!seen.insert(op).second) {
                    return;
                }
                if (op->is_intrinsic(Call::mux) && op->args.size() >= 3 &&
                    expr_uses_any_var(op->args[0], rvar_derived) &&
                    !expr_uses_any_var(op->args[0], pure_var_set)) {
                    const int m = static_cast<int>(op->args.size()) - 1;
                    if (m > max_branches) {
                        max_branches = (std::min)(16, m);
                    }
                }
                self->visit_base(op);
            });
    }
    if (def.predicate().defined()) {
        Expr pred = unfold_small_lets(def.predicate(), max_let_nodes);
        if (expr_uses_any_var(pred, rvar_derived) && !expr_uses_any_var(pred, pure_var_set)) {
            max_branches = (std::max)(max_branches, 2);
        }
    }
    return max_branches;
}

int int_log2_floor(int v) {
    int lg = 0;
    while (v >= 2) {
        v >>= 1;
        ++lg;
    }
    return lg;
}

// Initializes topological `FuncNode` entries and name-to-index maps from `order` and `env`.
void initialize_topological_nodes(const std::vector<std::string> &order,
                                  const std::map<std::string, Function> &env,
                                  const std::set<std::string> &output_names,
                                  FuncGraphInfo &dag,
                                  std::unordered_map<std::string, int> &lookup_index) {
    const int num_nodes = static_cast<int>(order.size());
    dag.nodes.resize(num_nodes);

    for (int i = 0; i < num_nodes; ++i) {
        FunctionPtr ptr = env.find(order[i])->second.get_contents();
        ptr.follow_global_wrappers = false;
        Function fn(ptr);

        FuncNode &node = dag.nodes[i];
        node.topo_index = i;
        node.func = fn;
        node.name = fn.name();
        node.is_output = (output_names.count(node.name) > 0 || output_names.count(order[i]) > 0);
        node.is_extern = fn.has_extern_definition();
        bool is_raw_image_wrapper = false;
        if (fn.has_pure_definition() && fn.updates().empty() && fn.values().size() == 1 &&
            fn.values()[0].defined()) {
            if (const Call *ic = fn.values()[0].as<Call>()) {
                is_raw_image_wrapper = (ic->call_type == Call::Image);
            }
        }
        node.is_wrapper = (fn.is_wrapper() != nullptr) || is_raw_image_wrapper;
        node.can_be_inlined = !node.is_output && !node.is_extern && fn.can_be_inlined();
        node.has_explicit_bounds_or_estimates =
            !fn.schedule().estimates().empty() || !fn.schedule().bounds().empty();
        node.pure_args = fn.args();
        if (fn.has_pure_definition() && !fn.values().empty()) {
            bool all_undef = true;
            for (const Expr &e : fn.values()) {
                if (!e.defined() || !is_undef(e)) {
                    all_undef = false;
                    break;
                }
            }
            node.is_pure_undef = all_undef;
        }
        node.output_types = fn.output_types();
        node.num_tuple_elements = std::max(1, static_cast<int>(node.output_types.size()));

        int bpp = 0;
        int min_eb = 8;
        for (const Type &t : node.output_types) {
            const int tb = std::max(1, t.bytes());
            bpp += tb;
            min_eb = std::min(min_eb, tb);
        }
        node.bytes_per_point = bpp > 0 ? bpp : 4;
        node.min_ast_elem_bytes = !node.output_types.empty() ? min_eb : 4;
        node.phase_period_per_dim.assign(std::max(0, fn.dimensions()), 1);

        dag.name_to_index[node.name] = i;
        lookup_index[node.name] = i;
        lookup_index[order[i]] = i;
    }
}

// Resolves `DimBound` for dimension `d` of `node` by cascading explicit `Func::bound()`,
// output buffer constraints, `set_estimate()`, downstream `boxes_required`, and update `boxes_provided`.
DimBound resolve_func_dim_bound(const Function &fn,
                                bool is_output,
                                int d,
                                int dims,
                                const FuncGraphTuningConfig &dtune,
                                const Scope<Interval> &param_scope,
                                const Box *propagated_req_box,
                                const Box &update_provided_box,
                                const Box *const_req_box,
                                const Box &const_update_box) {
    const std::string &var = fn.args()[d];
    const auto &sched_bounds = fn.schedule().bounds();
    const auto &sched_estimates = fn.schedule().estimates();
    const auto &out_bufs = fn.output_buffers();

    std::optional<int64_t> resolved_min;
    std::optional<int64_t> resolved_ext;
    bool min_is_const = false;
    bool ext_is_const = false;

    if (auto sb_it = sched_bounds.find(var); sb_it != sched_bounds.end()) {
        if (auto cm = try_eval_const_i64(sb_it->second.min)) {
            resolved_min = *cm;
            min_is_const = true;
        } else if (auto em = try_eval_estimated_i64(sb_it->second.min, param_scope, false)) {
            resolved_min = *em;
        }
        if (auto ce = try_eval_const_i64(sb_it->second.extent)) {
            resolved_ext = std::max<int64_t>(1, *ce);
            ext_is_const = true;
        } else if (auto ee = try_eval_estimated_i64(sb_it->second.extent, param_scope, true)) {
            resolved_ext = std::max<int64_t>(1, *ee);
        }
    }

    if (!out_bufs.empty() && d < out_bufs[0].dimensions()) {
        const Parameter &ob = out_bufs[0];
        if (ob.buffer().defined()) {
            resolved_min = ob.buffer().dim(d).min();
            resolved_ext = std::max<int64_t>(1, ob.buffer().dim(d).extent());
            min_is_const = true;
            ext_is_const = true;
        } else {
            if (!resolved_min) {
                if (auto cm = try_eval_const_i64(ob.min_constraint(d))) {
                    resolved_min = *cm;
                    min_is_const = true;
                } else {
                    resolved_min = try_eval_estimated_i64(ob.min_constraint(d), param_scope, false);
                }
            }
            if (!resolved_ext) {
                if (auto ce = try_eval_const_i64(ob.extent_constraint(d))) {
                    resolved_ext = std::max<int64_t>(1, *ce);
                    ext_is_const = true;
                } else if (auto ee = try_eval_estimated_i64(ob.extent_constraint(d), param_scope, true)) {
                    resolved_ext = std::max<int64_t>(1, *ee);
                }
            }
        }
    }

    if (!resolved_min || !resolved_ext) {
        for (int e_idx = static_cast<int>(sched_estimates.size()) - 1; e_idx >= 0; --e_idx) {
            if (sched_estimates[e_idx].var != var) {
                continue;
            }
            if (!resolved_min && sched_estimates[e_idx].min.defined()) {
                resolved_min = try_eval_estimated_i64(sched_estimates[e_idx].min, param_scope, false);
            }
            if (!resolved_ext && sched_estimates[e_idx].extent.defined()) {
                if (auto ee = try_eval_estimated_i64(sched_estimates[e_idx].extent, param_scope, true)) {
                    resolved_ext = std::max<int64_t>(1, *ee);
                }
            }
            if (resolved_min && resolved_ext) {
                break;
            }
        }
        if ((!resolved_min || !resolved_ext) && !out_bufs.empty() && d < out_bufs[0].dimensions()) {
            const Parameter &ob = out_bufs[0];
            if (!resolved_min) {
                resolved_min = try_eval_estimated_i64(ob.min_constraint_estimate(d), param_scope, false);
            }
            if (!resolved_ext) {
                if (auto ee = try_eval_estimated_i64(ob.extent_constraint_estimate(d), param_scope, true)) {
                    resolved_ext = std::max<int64_t>(1, *ee);
                }
            }
        }
    }

    auto apply_interval_fallback = [&](const Interval &iv) {
        auto bmin = try_eval_estimated_i64(iv.min, param_scope, false);
        auto bmax = try_eval_estimated_i64(iv.max, param_scope, true);
        if (bmin && bmax && *bmax >= *bmin && (*bmax - *bmin + 1) <= kMaxSaneDimExtent) {
            if (!resolved_min) {
                resolved_min = *bmin;
            }
            if (!resolved_ext) {
                resolved_ext = *bmax - *bmin + 1;
            }
        }
    };

    if (!is_output && (!resolved_min || !resolved_ext) &&
        const_req_box != nullptr && static_cast<size_t>(d) < const_req_box->size()) {
        auto cmin = try_eval_const_i64((*const_req_box)[d].min);
        auto cmax = try_eval_const_i64((*const_req_box)[d].max);
        bool upd_ok = true;
        if (!fn.updates().empty()) {
            bool pure_lhs_on_all_updates = (static_cast<size_t>(d) < fn.args().size());
            if (pure_lhs_on_all_updates) {
                const std::string &pvar = fn.args()[static_cast<size_t>(d)];
                for (const Definition &udef : fn.updates()) {
                    if (static_cast<size_t>(d) >= udef.args().size()) {
                        pure_lhs_on_all_updates = false;
                        break;
                    }
                    const Variable *uv = udef.args()[static_cast<size_t>(d)].as<Variable>();
                    if (!uv || uv->name != pvar || uv->reduction_domain.defined()) {
                        pure_lhs_on_all_updates = false;
                        break;
                    }
                }
            }
            if (!pure_lhs_on_all_updates) {
                if (static_cast<size_t>(d) >= const_update_box.size()) {
                    upd_ok = false;
                } else {
                    auto umin = try_eval_const_i64(const_update_box[d].min);
                    auto umax = try_eval_const_i64(const_update_box[d].max);
                    if (!umin || !umax) {
                        upd_ok = false;
                    } else if (cmin && cmax) {
                        cmin = (std::min)(*cmin, *umin);
                        cmax = (std::max)(*cmax, *umax);
                    }
                }
            }
        }
        if (upd_ok && cmin && cmax && *cmax >= *cmin && (*cmax - *cmin + 1) <= kMaxSaneDimExtent) {
            if (!resolved_min) {
                resolved_min = *cmin;
                min_is_const = true;
            }
            if (!resolved_ext) {
                resolved_ext = *cmax - *cmin + 1;
                ext_is_const = true;
            }
        }
    }

    if ((!resolved_min || !resolved_ext) && propagated_req_box != nullptr &&
        static_cast<size_t>(d) < propagated_req_box->size()) {
        apply_interval_fallback((*propagated_req_box)[d]);
    }
    if ((!resolved_min || !resolved_ext) && static_cast<size_t>(d) < update_provided_box.size()) {
        apply_interval_fallback(update_provided_box[d]);
    }

    DimBound db;
    db.var = var;
    db.min_est = resolved_min.value_or(0);
    db.extent_est = std::clamp<int64_t>(
        resolved_ext.value_or(default_extent_for_dim(var, d, dims, dtune)),
        1, kMaxSaneDimExtent);
    db.is_constant = (min_is_const && ext_is_const);
    db.is_rvar = false;
    return db;
}

// Propagates `root_bounds` and `estimated_root_bytes` backward from outputs to producers.
void propagate_root_bounds_backward(const std::vector<std::string> &order,
                                    const FuncGraphTuningConfig &dtune,
                                    const Scope<Interval> &param_scope,
                                    const FuncValueBounds &func_val_bounds,
                                    FuncGraphInfo &dag) {
    const int num_nodes = static_cast<int>(dag.nodes.size());
    std::map<std::string, Box> required_boxes;
    std::map<std::string, Box> const_required_boxes;

    for (int i = num_nodes - 1; i >= 0; --i) {
        FuncNode &node = dag.nodes[i];
        const Function &fn = node.func;
        const int dims = static_cast<int>(fn.args().size());
        node.root_bounds.resize(dims);

        auto req_it = required_boxes.find(node.name);
        if (req_it == required_boxes.end() && order[i] != node.name) {
            req_it = required_boxes.find(order[i]);
        }
        const Box *req_box_ptr = (req_it != required_boxes.end()) ? &req_it->second : nullptr;

        auto creq_it = const_required_boxes.find(node.name);
        if (creq_it == const_required_boxes.end() && order[i] != node.name) {
            creq_it = const_required_boxes.find(order[i]);
        }
        const Box *creq_box_ptr = (creq_it != const_required_boxes.end()) ? &creq_it->second : nullptr;

        Box update_provided_box;
        Box const_update_box;
        if (!node.is_extern && !fn.updates().empty()) {
            for (const Definition &upd : fn.updates()) {
                Scope<Interval> upd_scope;
                Scope<Interval> const_upd_scope;
                upd_scope.set_containing_scope(&param_scope);
                for (const ReductionVariable &rv : upd.schedule().rvars()) {
                    int64_t rmin = try_eval_estimated_i64(rv.min, param_scope, false).value_or(0);
                    int64_t rext = std::max<int64_t>(
                        1, try_eval_estimated_i64(rv.extent, param_scope, true)
                               .value_or(dtune.default_high_dim_extent));
                    upd_scope.push(rv.var, Interval(clamp_i32_expr(rmin), clamp_i32_expr(rmin + rext - 1)));
                    auto crmin = try_eval_const_i64(rv.min);
                    auto crext = try_eval_const_i64(rv.extent);
                    if (crmin && crext && *crext >= 1) {
                        const_upd_scope.push(rv.var, Interval(clamp_i32_expr(*crmin),
                                                              clamp_i32_expr(*crmin + *crext - 1)));
                    }
                }
                Box b(upd.args().size());
                Box cb(upd.args().size());
                for (size_t d = 0; d < upd.args().size(); ++d) {
                    b[d] = bounds_of_expr_in_scope(upd.args()[d], upd_scope, func_val_bounds);
                    cb[d] = bounds_of_expr_in_scope(upd.args()[d], const_upd_scope, func_val_bounds);
                }
                merge_boxes(update_provided_box, b);
                merge_boxes(const_update_box, cb);
            }
        }

        int64_t pts = 1;
        for (int d = 0; d < dims; ++d) {
            node.root_bounds[d] = resolve_func_dim_bound(
                fn, node.is_output, d, dims, dtune, param_scope,
                req_box_ptr, update_provided_box, creq_box_ptr, const_update_box);
            pts = saturating_mul_i64(pts, std::max<int64_t>(1, node.root_bounds[d].extent_est));
        }
        node.estimated_root_points = std::max<int64_t>(1, pts);
        node.estimated_root_bytes = std::max<int64_t>(
            node.bytes_per_point, saturating_mul_i64(node.estimated_root_points, node.bytes_per_point));

        Scope<Interval> pure_scope;
        Scope<Interval> const_pure_scope;
        pure_scope.set_containing_scope(&param_scope);
        for (const DimBound &db : node.root_bounds) {
            pure_scope.push(db.var, Interval(clamp_i32_expr(db.min_est),
                                             clamp_i32_expr(db.min_est + db.extent_est - 1)));
            if (db.is_constant) {
                const_pure_scope.push(db.var, Interval(clamp_i32_expr(db.min_est),
                                                       clamp_i32_expr(db.min_est + db.extent_est - 1)));
            }
        }

        if (node.is_extern) {
            if (fn.extern_definition_proxy_expr().defined()) {
                merge_box_map(required_boxes,
                              boxes_required(fn.extern_definition_proxy_expr(), pure_scope, func_val_bounds));
            }
            for (const ExternFuncArgument &ext_arg : fn.extern_arguments()) {
                if (ext_arg.is_expr() && ext_arg.expr.defined()) {
                    merge_box_map(required_boxes, boxes_required(ext_arg.expr, pure_scope, func_val_bounds));
                } else if (ext_arg.is_func() && ext_arg.func.defined() &&
                           !fn.extern_definition_proxy_expr().defined()) {
                    Function prod_fn(ext_arg.func);
                    Box fallback_box(prod_fn.dimensions());
                    for (int pd = 0; pd < prod_fn.dimensions(); ++pd) {
                        if (pd < dims) {
                            fallback_box[pd] = Interval(
                                clamp_i32_expr(node.root_bounds[pd].min_est),
                                clamp_i32_expr(node.root_bounds[pd].min_est + node.root_bounds[pd].extent_est - 1));
                        } else {
                            int64_t def_ext = default_extent_for_dim(prod_fn.args()[pd], pd, prod_fn.dimensions(), dtune);
                            fallback_box[pd] = Interval(clamp_i32_expr(0), clamp_i32_expr(def_ext - 1));
                        }
                    }
                    std::map<std::string, Box> single_map{{prod_fn.name(), fallback_box}};
                    merge_box_map(required_boxes, single_map);
                }
            }
            continue;
        }

        auto propagate_def_boxes = [&](const Definition &def) {
            if (!def.defined()) {
                return;
            }
            Scope<Interval> stage_scope;
            Scope<Interval> const_stage_scope;
            stage_scope.set_containing_scope(&pure_scope);
            const_stage_scope.set_containing_scope(&const_pure_scope);
            for (const ReductionVariable &rv : def.schedule().rvars()) {
                int64_t rmin = try_eval_estimated_i64(rv.min, stage_scope, false).value_or(0);
                int64_t rext = std::max<int64_t>(1, try_eval_estimated_i64(rv.extent, stage_scope, true).value_or(16));
                stage_scope.push(rv.var, Interval(clamp_i32_expr(rmin), clamp_i32_expr(rmin + rext - 1)));
                auto crmin = try_eval_const_i64(rv.min);
                auto crext = try_eval_const_i64(rv.extent);
                if (crmin && crext && *crext >= 1) {
                    const_stage_scope.push(rv.var, Interval(clamp_i32_expr(*crmin),
                                                            clamp_i32_expr(*crmin + *crext - 1)));
                }
            }
            for (const Expr &v : def.values()) {
                if (v.defined()) {
                    merge_box_map(required_boxes, boxes_required(v, stage_scope, func_val_bounds));
                    merge_box_map(const_required_boxes, boxes_required(v, const_stage_scope, func_val_bounds));
                }
            }
            for (const Expr &a : def.args()) {
                if (a.defined()) {
                    merge_box_map(required_boxes, boxes_required(a, stage_scope, func_val_bounds));
                    merge_box_map(const_required_boxes, boxes_required(a, const_stage_scope, func_val_bounds));
                }
            }
            if (def.predicate().defined()) {
                merge_box_map(required_boxes, boxes_required(def.predicate(), stage_scope, func_val_bounds));
                merge_box_map(const_required_boxes, boxes_required(def.predicate(), const_stage_scope, func_val_bounds));
            }
        };

        propagate_def_boxes(fn.definition());
        for (const Definition &upd : fn.updates()) {
            propagate_def_boxes(upd);
        }
    }
}

// Populates `StageAnalysis` and incoming `EdgeFootprint`s for an extern `FuncNode`.
void analyze_extern_func_node(int node_idx,
                              const std::unordered_map<std::string, int> &lookup_index,
                              FuncGraphInfo &dag,
                              std::vector<std::vector<std::pair<bool, bool>>> &edge_decimates_xy,
                              std::vector<std::vector<std::pair<bool, bool>>> &edge_upsamples_xy) {
    FuncNode &node = dag.nodes[node_idx];
    const Function &fn = node.func;

    StageAnalysis sa;
    sa.stage_index = 0;
    sa.is_pure = true;
    sa.pure_dims = node.root_bounds;
    sa.ops.stores = node.num_tuple_elements;

    std::unordered_set<const IRNode *> visited_lets;
    if (fn.extern_definition_proxy_expr().defined()) {
        count_expr_ops(fn.extern_definition_proxy_expr(), sa.ops, visited_lets);
    }
    for (const ExternFuncArgument &ext_arg : fn.extern_arguments()) {
        if (ext_arg.is_expr() && ext_arg.expr.defined()) {
            count_expr_ops(ext_arg.expr, sa.ops, visited_lets);
            continue;
        }
        if (!ext_arg.is_func() || !ext_arg.func.defined()) {
            continue;
        }
        sa.ops.loads += 1;
        Function prod_fn(ext_arg.func);
        auto pit = lookup_index.find(prod_fn.name());
        if (pit == lookup_index.end() || pit->second == node_idx) {
            continue;
        }
        FuncNode &prod_node = dag.nodes[pit->second];
        if (std::find(node.producers.begin(), node.producers.end(), prod_node.name) == node.producers.end()) {
            node.producers.push_back(prod_node.name);
        }
        if (std::find(prod_node.consumers.begin(), prod_node.consumers.end(), node.name) == prod_node.consumers.end()) {
            prod_node.consumers.push_back(node.name);
        }
        EdgeFootprint ef;
        ef.producer_name = prod_node.name;
        ef.consumer_name = node.name;
        ef.consumer_stage = 0;
        ef.is_pointwise = false;
        ef.stencil_span_per_dim.assign(prod_fn.dimensions(), 1);
        node.incoming_edges.push_back(std::move(ef));
        edge_decimates_xy[node_idx].push_back({false, false});
        edge_upsamples_xy[node_idx].push_back({false, false});
    }
    node.stages.push_back(std::move(sa));
}

// Analyzes update-stage sequential recurrences, scatter LHS writes, and RVar associativity.
void analyze_update_stage_hazards_and_associativity(
    int node_idx,
    const Definition &def,
    const std::vector<std::string> &f_args,
    const std::set<std::string> &rvar_set,
    const std::vector<CollectedCallSite> &call_sites,
    const std::unordered_map<std::string, int> &lookup_index,
    const FuncNode &node,
    StageAnalysis &sa) {
    std::vector<Expr> unfolded_lhs;
    unfolded_lhs.reserve(def.args().size());
    for (const Expr &a : def.args()) {
        unfolded_lhs.push_back(unfold_small_lets(a));
    }

    for (const CollectedCallSite &cs : call_sites) {
        if (cs.call_type != Call::Halide) {
            continue;
        }
        auto cit = lookup_index.find(cs.target_name);
        if ((cit != lookup_index.end() && cit->second == node_idx) || cs.target_name == node.name) {
            const size_t n_cmp = std::min(unfolded_lhs.size(), cs.unfolded_args.size());
            for (size_t d = 0; d < n_cmp; ++d) {
                Expr diff = simplify(cs.unfolded_args[d] - unfolded_lhs[d]);
                if (!is_const_zero(diff) &&
                    (expr_uses_any_var(unfolded_lhs[d], rvar_set) ||
                     expr_uses_any_var(cs.unfolded_args[d], rvar_set))) {
                    sa.has_sequential_self_dep = true;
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
    Scope<int> empty_let_scope;
    for (size_t d = 0; d < unfolded_lhs.size(); ++d) {
        const Expr &lhs_a = unfolded_lhs[d];
        const Variable *v = lhs_a.as<Variable>();
        const bool is_matching_pure_var =
            (v && !v->param.defined() && !v->reduction_domain.defined() &&
             d < f_args.size() && v->name == f_args[d]);
        if (is_matching_pure_var || is_const(lhs_a)) {
            continue;
        }
        if (expr_has_data_load(lhs_a, empty_let_scope) ||
            (!sa.has_sequential_self_dep && any_impure_rvar && expr_uses_any_var(lhs_a, rvar_set))) {
            sa.has_scatter_store = true;
            break;
        }
    }

    if (!sa.rvars.empty()) {
        const bool is_assoc = (sa.algebra.contraction.has_value() && sa.algebra.contraction->associative) ||
                              (sa.algebra.scatter.has_value() && sa.algebra.scatter->associative);
        const bool is_comm = (sa.algebra.contraction.has_value() && sa.algebra.contraction->commutative) ||
                             (sa.algebra.scatter.has_value() && sa.algebra.scatter->commutative);
        sa.rvar_is_associative.resize(sa.rvars.size(), false);
        for (size_t rv_i = 0; rv_i < sa.rvars.size(); ++rv_i) {
            sa.rvar_is_associative[rv_i] =
                is_assoc && !sa.has_sequential_self_dep &&
                (sa.rvars.size() == 1 || rv_i + 1 == sa.rvars.size() || is_comm);
        }
    }
}

// Invariant 4 (Variance-Guided Loop Commutation) — Static Variance Detector.
// Approach: Inspects an update `Definition`'s `RDom::where` predicate and `Select` (`mux`) branch
//   conditions to determine whether control flow or buffer selection depends on `RVar`s while
//   remaining invariant with respect to the stage's stride-1 SIMD pure variable `stride1_var`.
// Key Points:
//   - When true (and `!has_sequential_self_dep && !has_scatter_store`), commuting the stride-1
//     pure loop (`xi, xo`) *inside* the `RVar` loops hoists predicate/selector evaluation out of
//     the inner SIMD loop while preserving exact per-pixel sequential `RVar` order.
//   - Inputs: `def`, `rvar_set`, `stride1_var`, `max_let_nodes`. Outputs: true if pure-invariant
//     `RVar` control/selection is present. Side effects: none.
bool detect_pure_invariant_rvar_control(const Definition &def,
                                        const std::set<std::string> &rvar_set,
                                        const std::string &stride1_var,
                                        int max_let_nodes) {
    if (rvar_set.empty() || stride1_var.empty()) {
        return false;
    }
    const std::set<std::string> s1_set = {stride1_var};

    if (def.predicate().defined() && !is_const_one(def.predicate())) {
        Expr pred = unfold_small_lets(def.predicate(), max_let_nodes);
        if (expr_uses_any_var(pred, rvar_set) && !expr_uses_any_var(pred, s1_set)) {
            return true;
        }
    }

    bool found = false;
    std::unordered_set<const IRNode *> visited;
    auto scan = [&](const Expr &root) {
        if (!root.defined() || found) {
            return;
        }
        visit_with(
            root,
            [&](auto *self, const Select *op) {
                if (found || !visited.insert(op).second) {
                    return;
                }
                Expr cond = unfold_small_lets(op->condition, max_let_nodes);
                if (expr_uses_any_var(cond, rvar_set) && !expr_uses_any_var(cond, s1_set)) {
                    found = true;
                    return;
                }
                self->visit_base(op);
            },
            [&](auto *self, const Call *op) {
                if (found || !visited.insert(op).second) {
                    return;
                }
                if (op->is_intrinsic(Call::mux) && op->args.size() >= 3) {
                    Expr sel_idx = unfold_small_lets(op->args[0], max_let_nodes);
                    if (expr_uses_any_var(sel_idx, rvar_set) && !expr_uses_any_var(sel_idx, s1_set)) {
                        found = true;
                        return;
                    }
                }
                self->visit_base(op);
            },
            [&](auto *self, const Let *op) {
                if (found || !visited.insert(op).second) {
                    return;
                }
                self->visit_base(op);
            });
    };

    for (const Expr &v : def.values()) {
        scan(v);
    }
    return found;
}

// Invariant 9 (Boundary-Clamp Amortization in Edge Staging) — Clamp/Select Detector.
// Approach: Identifies pure single-stage definitions whose RHS evaluates coordinate-dependent
//   `Select`, `Min`, or `Max` expressions (such as `BoundaryConditions::repeat_edge`,
//   `constant_exterior`, or `mirror_image` wrappers).
// Key Points:
//   - Inlining such a producer into a $K$-tap stencil duplicates clamp/select evaluation $K$ times
//     per output point; staging it via `.in()` or tile buffers amortizes boundary logic to $1\times$.
//   - Inputs: `def`, `pure_var_set`, `max_let_nodes`. Outputs: true if coordinate clamp/select
//     is present. Side effects: none.
bool detect_boundary_clamp_select(const Definition &def,
                                  const std::set<std::string> &pure_var_set,
                                  int max_let_nodes) {
    if (pure_var_set.empty()) {
        return false;
    }
    bool found = false;
    std::unordered_set<const IRNode *> visited;
    for (const Expr &v : def.values()) {
        if (!v.defined() || found) {
            break;
        }
        Expr unfolded = unfold_small_lets(v, max_let_nodes);
        visit_with(unfolded, [&](auto *self, const Select *op) {
            if (found || !visited.insert(op).second) {
                return;
            }
            if (expr_uses_any_var(op->condition, pure_var_set)) {
                found = true;
                return;
            }
            self->visit_base(op); }, [&](auto *self, const Call *op) {
            if (found || !visited.insert(op).second) {
                return;
            }
            if (op->call_type == Call::Image || op->call_type == Call::Halide) {
                for (const Expr &arg : op->args) {
                    if (arg.as<Min>() || arg.as<Max>() || arg.as<Select>()) {
                        if (expr_uses_any_var(arg, pure_var_set)) {
                            found = true;
                            return;
                        }
                    }
                }
            }
            self->visit_base(op); });
    }
    return found;
}

// Extension 2 (AST Modular Phase Period & Narrowest Element Width Discovery).
// Approach: Scans unfolded stage values and predicates for `Mod(e, m)`, `Div(e, m)`, and
//   `shift_right(e, k)` where `e` depends on a single pure dimension `f_args[d]` and
//   `2 <= m <= max_phase_period`, accumulating `P_d = lcm(P_d, m)`, while tracking the
//   minimum loaded/stored element byte width (`min_elem_bytes_inout`).
// Key Points:
//   - Aligning splits/unrolls to `P_d` folds interleaved/Bayer phase `Select`s via Halide's
//     `Deinterleave` and `Simplify`, while `min_elem_bytes_inout` sizes full-register narrow SIMD loads.
void extract_ast_phase_periods_and_min_bytes(const Definition &def,
                                             const std::vector<std::string> &f_args,
                                             const std::vector<CollectedCallSite> &call_sites,
                                             int max_phase_period,
                                             int max_let_nodes,
                                             std::vector<int> &phase_periods_inout,
                                             int &min_elem_bytes_inout) {
    for (const CollectedCallSite &cs : call_sites) {
        if (cs.value_type.bits() >= 8) {
            min_elem_bytes_inout = std::min(min_elem_bytes_inout, std::max(1, cs.value_type.bytes()));
        }
    }
    for (const Expr &v : def.values()) {
        if (v.defined() && v.type().bits() >= 8) {
            min_elem_bytes_inout = std::min(min_elem_bytes_inout, std::max(1, v.type().bytes()));
        }
    }
    if (f_args.empty() || max_phase_period < 2) {
        return;
    }
    if (phase_periods_inout.size() < f_args.size()) {
        phase_periods_inout.resize(f_args.size(), 1);
    }
    const std::set<std::string> pure_set(f_args.begin(), f_args.end());
    auto record_modulus = [&](const Expr &num_expr, int64_t m) {
        if (m < 2 || m > max_phase_period) {
            return;
        }
        std::set<std::string> used;
        collect_free_vars(num_expr, pure_set, used);
        if (used.size() != 1) {
            return;
        }
        const std::string &vname = *used.begin();
        for (size_t d = 0; d < f_args.size(); ++d) {
            if (f_args[d] == vname) {
                const int next_lcm = std::lcm(phase_periods_inout[d], static_cast<int>(m));
                if (next_lcm <= max_phase_period) {
                    phase_periods_inout[d] = next_lcm;
                }
                break;
            }
        }
    };

    std::unordered_set<const IRNode *> visited;
    auto scan = [&](const Expr &raw) {
        if (!raw.defined()) {
            return;
        }
        Expr e = unfold_small_lets(raw, max_let_nodes);
        visit_with(
            e,
            [&](auto *self, const Mod *op) {
                if (!visited.insert(op).second) {
                    return;
                }
                if (auto m = as_const_int(op->b)) {
                    record_modulus(op->a, *m);
                }
                self->visit_base(op);
            },
            [&](auto *self, const Div *op) {
                if (!visited.insert(op).second) {
                    return;
                }
                if (auto m = as_const_int(op->b)) {
                    record_modulus(op->a, *m);
                }
                self->visit_base(op);
            },
            [&](auto *self, const Call *op) {
                if (!visited.insert(op).second) {
                    return;
                }
                if (op->is_intrinsic(Call::shift_right) && op->args.size() == 2) {
                    if (auto sh = as_const_int(op->args[1]); sh && *sh >= 1 && *sh <= 4) {
                        record_modulus(op->args[0], int64_t{1} << static_cast<int>(*sh));
                    }
                }
                self->visit_base(op);
            });
    };

    for (const Expr &v : def.values()) {
        scan(v);
    }
    if (def.predicate().defined()) {
        scan(def.predicate());
    }
}

// Extension 1 (Operand Reuse-Matrix Axis Selection).
// Approach: Builds the pure-dimension x RVar-operand incidence relation for associative update
//   stages, counting per pure axis `d` how many `RVar`-indexed operands are stride-1 coalesced
//   along `d` (`arg 0` unit-stride) vs. invariant/broadcast along `d` (independent of `v_d`).
// Key Points:
//   - Selects `sa.reuse_lane_dim` when an axis simultaneously coalesces >= 1 `RVar` operand and
//     broadcasts >= 1 `RVar` operand (e.g., channel `c` in `conv_layer` / `d` in `pointwise_convolved`),
//     and ranks orthogonal `broadcast_partner_dims` for outer-product register blocking.
void analyze_stage_operand_reuse_matrix(const std::vector<CollectedCallSite> &call_sites,
                                        const std::set<std::string> &pure_var_set,
                                        const std::set<std::string> &rvar_set,
                                        int node_idx,
                                        const std::unordered_map<std::string, int> &lookup_index,
                                        StageAnalysis &sa) {
    if (sa.is_pure || sa.rvars.empty() || sa.pure_dims.empty() ||
        sa.has_scatter_store || sa.has_sequential_self_dep) {
        return;
    }

    struct RVarOperandInfo {
        std::vector<Expr> args;
    };
    std::map<std::string, RVarOperandInfo> rvar_operands;
    for (const CollectedCallSite &cs : call_sites) {
        if (cs.call_type == Call::Halide) {
            auto cit = lookup_index.find(cs.target_name);
            if (cit != lookup_index.end() && cit->second == node_idx) {
                continue;
            }
        }
        bool uses_rvar = false;
        for (const Expr &a : cs.unfolded_args) {
            if (expr_uses_any_var(a, rvar_set)) {
                uses_rvar = true;
                break;
            }
        }
        if (!uses_rvar) {
            continue;
        }
        const std::string key = (cs.call_type == Call::Halide ? "F:" : "I:") + cs.target_name;
        if (rvar_operands.find(key) == rvar_operands.end()) {
            rvar_operands.emplace(key, RVarOperandInfo{cs.unfolded_args});
        }
    }
    if (rvar_operands.size() < 2) {
        return;
    }

    const int n_pure = static_cast<int>(sa.pure_dims.size());
    std::vector<int> coalesced(static_cast<size_t>(n_pure), 0);
    std::vector<int> broadcast(static_cast<size_t>(n_pure), 0);

    for (int d = 0; d < n_pure; ++d) {
        const std::string &vd = sa.pure_dims[static_cast<size_t>(d)].var;
        const std::set<std::string> vd_set{vd};
        for (const auto &[_, op_info] : rvar_operands) {
            bool uses_vd = false;
            for (const Expr &a : op_info.args) {
                if (expr_uses_any_var(a, vd_set)) {
                    uses_vd = true;
                    break;
                }
            }
            if (!uses_vd) {
                ++broadcast[static_cast<size_t>(d)];
                continue;
            }
            if (!op_info.args.empty()) {
                LinearCoordPattern pat0 = match_linear_coord(op_info.args[0], pure_var_set);
                if (pat0.matched && pat0.pure_var == vd && pat0.mul_factor == 1 && pat0.div_factor == 1) {
                    ++coalesced[static_cast<size_t>(d)];
                }
            }
        }
    }

    int best_lane = -1;
    int best_score = -1;
    for (int d = 0; d < n_pure; ++d) {
        if (sa.pure_dims[static_cast<size_t>(d)].extent_est < 8) {
            continue;
        }
        if (coalesced[static_cast<size_t>(d)] >= 1 && broadcast[static_cast<size_t>(d)] >= 1) {
            const int score = 2 * coalesced[static_cast<size_t>(d)] + broadcast[static_cast<size_t>(d)];
            if (score > best_score) {
                best_score = score;
                best_lane = d;
            }
        }
    }
    sa.reuse_lane_dim = best_lane;
    if (best_lane < 0) {
        return;
    }

    std::vector<std::pair<int64_t, int>> partners;
    for (int d = 0; d < n_pure; ++d) {
        if (d == best_lane || sa.pure_dims[static_cast<size_t>(d)].extent_est < 2 ||
            broadcast[static_cast<size_t>(d)] < 1) {
            continue;
        }
        const int64_t rank_key = static_cast<int64_t>(broadcast[static_cast<size_t>(d)]) * 1024 +
                                 std::min<int64_t>(sa.pure_dims[static_cast<size_t>(d)].extent_est, 512);
        partners.emplace_back(rank_key, d);
    }
    std::stable_sort(partners.begin(), partners.end(), [](const auto &a, const auto &b) {
        return a.first > b.first;
    });
    for (const auto &[_, d] : partners) {
        sa.broadcast_partner_dims.push_back(d);
    }
}

// Marks structural cut points via `Fusion` (`solve_fusion_cuts`).
void mark_structural_cut_nodes(const Target &target,
                               const HardwareProfile &hw,
                               const TuningConfig &tuning,
                               FuncGraphInfo &dag) {
    solve_fusion_cuts(target, hw, tuning, dag);
}

// Sets `FuncNode::round_up_safe`. A `RoundUp` split over-computes up to `factor - 1` extra points,
// which is harmless for a Halide-allocated intermediate unless the extra points widen the region
// read from a pipeline input or output buffer (callers size those exactly). Each producer edge is
// probed with the consumer's pure domain set to (-inf, +inf): if the required box stays bounded
// (clamped / boundary-conditioned access) widening stops there; otherwise it propagates to the
// producer, which must itself be widening-safe. Nodes are in topological order (producers first).
void mark_round_up_safe_funcs(const Scope<Interval> &param_scope,
                              const FuncValueBounds &func_val_bounds,
                              FuncGraphInfo &dag) {
    const size_t n = dag.nodes.size();
    std::vector<bool> widening_safe(n, false);
    for (size_t i = 0; i < n; ++i) {
        FuncNode &node = dag.nodes[i];
        if (node.is_extern || node.is_output) {
            continue;
        }
        bool safe = true;
        try {
            const Function &fn = node.func;
            for (size_t s = 0; s < node.stages.size() && safe; ++s) {
                const Definition &def = (s == 0) ? fn.definition() : fn.updates()[s - 1];
                Scope<Interval> scope;
                scope.set_containing_scope(&param_scope);
                for (const std::string &arg : fn.args()) {
                    scope.push(arg, Interval::everything());
                }
                for (const DimBound &rv : node.stages[s].rvars) {
                    scope.push(rv.var, Interval(clamp_i32_expr(rv.min_est),
                                                clamp_i32_expr(rv.min_est + rv.extent_est - 1)));
                }
                std::map<std::string, Box> boxes;
                std::vector<Expr> exprs = def.values();
                exprs.insert(exprs.end(), def.args().begin(), def.args().end());
                exprs.push_back(def.predicate());
                for (const Expr &e : exprs) {
                    if (e.defined()) {
                        merge_box_map(boxes, boxes_required(e, scope, func_val_bounds));
                    }
                }
                for (const auto &[callee, box] : boxes) {
                    bool bounded = true;
                    for (size_t d = 0; d < box.size(); ++d) {
                        bounded = bounded && box[d].is_bounded();
                    }
                    if (bounded || callee == node.name) {
                        continue;
                    }
                    auto it = dag.name_to_index.find(callee);
                    if (it == dag.name_to_index.end() || it->second >= static_cast<int>(i) ||
                        !widening_safe[it->second]) {
                        safe = false;
                        break;
                    }
                }
            }
        } catch (...) {
            safe = false;
        }
        widening_safe[i] = safe;

        bool extern_consumer = false;
        for (const std::string &c : node.consumers) {
            const FuncNode *cn = dag.find_node(c);
            extern_consumer = extern_consumer || cn == nullptr || cn->is_extern;
        }
        node.round_up_safe = safe && !extern_consumer;
    }
}

// Partitions `dag.nodes` into coarsened `Subgraph`s rooted at structural cut nodes.
void partition_func_graph_into_subgraphs(const TuningConfig &tuning, FuncGraphInfo &dag) {
    const int num_nodes = static_cast<int>(dag.nodes.size());
    std::vector<int> owner_cut(num_nodes, -1);

    for (int i = num_nodes - 1; i >= 0; --i) {
        FuncNode &node = dag.nodes[i];
        if (node.is_structural_cut) {
            owner_cut[i] = i;
            continue;
        }

        std::set<int> consumer_cuts;
        for (const std::string &cname : node.consumers) {
            auto cit = dag.name_to_index.find(cname);
            if (cit != dag.name_to_index.end() && owner_cut[cit->second] >= 0) {
                consumer_cuts.insert(owner_cut[cit->second]);
            }
        }

        if (consumer_cuts.size() == 1) {
            owner_cut[i] = *consumer_cuts.begin();
        } else if (consumer_cuts.empty()) {
            node.is_structural_cut = true;
            node.cut_reason = "isolated_sink";
            owner_cut[i] = i;
        } else {
            int64_t ops = 0;
            for (const StageAnalysis &sa : node.stages) {
                ops += sa.ops.total_alu_ops() + sa.ops.loads;
            }
            if (node.func.can_be_inlined() &&
                (node.prefer_inline || ops <= tuning.func_graph.shared_helper_inline_max_ops)) {
                owner_cut[i] = *consumer_cuts.rbegin();
            } else {
                node.is_structural_cut = true;
                node.cut_reason = "shared_across_subgraphs";
                owner_cut[i] = i;
            }
        }
    }

    std::map<int, int> cut_to_subgraph;
    for (int i = 0; i < num_nodes; ++i) {
        const int cut_idx = owner_cut[i];
        if (cut_to_subgraph.find(cut_idx) == cut_to_subgraph.end()) {
            const int sg_id = static_cast<int>(dag.subgraphs.size());
            cut_to_subgraph[cut_idx] = sg_id;
            Subgraph sg;
            sg.id = sg_id;
            dag.subgraphs.push_back(std::move(sg));
        }
    }

    for (int i = 0; i < num_nodes; ++i) {
        const int sg_id = cut_to_subgraph[owner_cut[i]];
        dag.nodes[i].subgraph_id = sg_id;
        Subgraph &sg = dag.subgraphs[sg_id];
        sg.func_indices.push_back(i);
        if (dag.nodes[i].is_structural_cut) {
            sg.root_cut_func_indices.push_back(i);
        }
    }

    for (Subgraph &sg : dag.subgraphs) {
        std::set<int> ext_prods;
        for (int fi : sg.func_indices) {
            for (const std::string &pname : dag.nodes[fi].producers) {
                auto pit = dag.name_to_index.find(pname);
                if (pit != dag.name_to_index.end() && dag.nodes[pit->second].subgraph_id != sg.id) {
                    ext_prods.insert(pit->second);
                }
            }
        }
        sg.external_producer_indices.assign(ext_prods.begin(), ext_prods.end());
    }
}

}  // namespace

FuncGraphInfo analyze_program_graph(const Pipeline &pipeline,
                                    const FuncGraphTuningConfig &dtune) {
    user_assert(pipeline.defined()) << "analyze_program_graph: pipeline is undefined\n";

    FuncGraphInfo dag;
    Pipeline mutable_pipe = pipeline;
    dag.inferred_args = mutable_pipe.infer_arguments();

    std::vector<Function> outputs;
    std::set<std::string> output_names;
    for (const Func &out_func : pipeline.outputs()) {
        outputs.push_back(out_func.function());
        output_names.insert(out_func.name());
    }

    std::map<std::string, Function> env;
    for (const Function &f : outputs) {
        std::map<std::string, Function> more_funcs = find_transitive_calls(f);
        env.insert(more_funcs.begin(), more_funcs.end());
    }
    const std::vector<std::string> order = topological_order(outputs, env);
    const int num_nodes = static_cast<int>(order.size());

    std::unordered_map<std::string, int> lookup_index;
    initialize_topological_nodes(order, env, output_names, dag, lookup_index);

    Scope<Interval> param_scope = build_parameter_scope(outputs, pipeline.requirements(), dtune);
    FuncValueBounds func_val_bounds =
        build_safe_func_value_bounds(order, env, dtune.value_bounds_max_func_graph_nodes);

    propagate_root_bounds_backward(order, dtune, param_scope, func_val_bounds, dag);

    std::vector<std::pair<int, int>> node_octaves_xy(num_nodes, {0, 0});
    std::vector<std::vector<std::pair<bool, bool>>> edge_decimates_xy(num_nodes);
    std::vector<std::vector<std::pair<bool, bool>>> edge_upsamples_xy(num_nodes);

    for (int i = 0; i < num_nodes; ++i) {
        FuncNode &node = dag.nodes[i];
        const Function &fn = node.func;
        const auto &f_args = fn.args();
        std::set<std::string> pure_var_set(f_args.begin(), f_args.end());
        std::unordered_map<std::string, DimBound> pure_bound_by_name;
        for (const DimBound &db : node.root_bounds) {
            pure_bound_by_name[db.var] = db;
        }

        if (!fn.output_buffers().empty() && fn.output_buffers()[0].dimensions() >= 2) {
            const Parameter &ob = fn.output_buffers()[0];
            std::optional<int64_t> s0 = try_eval_const_i64(ob.stride_constraint(0));
            for (int od = 1; od < ob.dimensions(); ++od) {
                std::optional<int64_t> sd = try_eval_const_i64(ob.stride_constraint(od));
                if (sd && *sd == 1 && (!s0 || *s0 > 1)) {
                    node.has_interleaved_output_stride = true;
                    node.prefers_interleaved_channels = true;
                    break;
                }
            }
        }
        if (node.root_bounds.size() >= 3 && !node.prefers_interleaved_channels) {
            int64_t ext0 = node.root_bounds[0].extent_est;
            int64_t ext1 = node.root_bounds[1].extent_est;
            int64_t ext2 = node.root_bounds[2].extent_est;
            if (((ext2 >= 2 && ext2 <= 4) && ext0 > 4 && ext1 > 4) ||
                ((ext0 >= 2 && ext0 <= 4) && ext1 > 4 && ext2 > 4)) {
                node.prefers_interleaved_channels = true;
            }
        }

        if (node.is_extern) {
            analyze_extern_func_node(i, lookup_index, dag, edge_decimates_xy, edge_upsamples_xy);
        } else {
            const int num_stages = 1 + static_cast<int>(fn.updates().size());
            node.stages.reserve(num_stages);

            for (int s = 0; s < num_stages; ++s) {
                const Definition &def = (s == 0) ? fn.definition() : fn.updates()[s - 1];
                StageAnalysis sa;
                sa.stage_index = s;
                sa.is_pure = (s == 0);

                // Extract unsplit pure_dims directly from fn.args() / def.args() (matching
                // Function.cpp) so pre-existing splits/reorders on partially-scheduled
                // pipelines never pollute StageAnalysis.
                if (s == 0) {
                    for (const std::string &arg_name : f_args) {
                        auto pb_it = pure_bound_by_name.find(arg_name);
                        if (pb_it != pure_bound_by_name.end()) {
                            sa.pure_dims.push_back(pb_it->second);
                        } else {
                            sa.pure_dims.push_back(DimBound{arg_name, 0, 64, false, false});
                        }
                    }
                } else {
                    const auto &upd_args = def.args();
                    for (size_t ai = 0; ai < upd_args.size() && ai < f_args.size(); ++ai) {
                        const Variable *v = upd_args[ai].as<Variable>();
                        if (v && !v->param.defined() && !v->reduction_domain.defined() &&
                            v->name == f_args[ai]) {
                            auto pb_it = pure_bound_by_name.find(v->name);
                            if (pb_it != pure_bound_by_name.end()) {
                                sa.pure_dims.push_back(pb_it->second);
                            } else {
                                sa.pure_dims.push_back(DimBound{v->name, 0, 64, false, false});
                            }
                        }
                    }
                }

                // Extract rvars from stage.schedule().rvars().
                Scope<Interval> stage_scope;
                stage_scope.set_containing_scope(&param_scope);
                for (const DimBound &db : node.root_bounds) {
                    stage_scope.push(db.var, Interval(clamp_i32_expr(db.min_est),
                                                      clamp_i32_expr(db.min_est + db.extent_est - 1)));
                }
                std::set<std::string> rvar_set;
                for (const ReductionVariable &rv : def.schedule().rvars()) {
                    auto cmin = try_eval_const_i64(rv.min);
                    auto cext = try_eval_const_i64(rv.extent);
                    int64_t rmin = cmin ? *cmin : try_eval_estimated_i64(rv.min, stage_scope, false).value_or(0);
                    int64_t rext = cext ? *cext : try_eval_estimated_i64(rv.extent, stage_scope, true).value_or(16);
                    rext = std::clamp<int64_t>(rext, 1, kMaxSaneDimExtent);

                    DimBound rdb;
                    rdb.var = rv.var;
                    rdb.min_est = rmin;
                    rdb.extent_est = rext;
                    rdb.is_constant = (cmin.has_value() && cext.has_value());
                    rdb.is_rvar = true;
                    sa.rvars.push_back(rdb);
                    rvar_set.insert(rv.var);
                    stage_scope.push(rv.var, Interval(clamp_i32_expr(rmin),
                                                      clamp_i32_expr(rmin + rext - 1)));
                }

                // Count OpCounts on RHS values, LHS args, and stage predicate.
                sa.ops.stores = static_cast<int64_t>(def.values().size());
                std::unordered_set<const IRNode *> visited_lets;
                for (const Expr &v : def.values()) {
                    count_expr_ops(v, sa.ops, visited_lets);
                }
                for (const Expr &a : def.args()) {
                    count_expr_ops(a, sa.ops, visited_lets);
                }
                if (def.predicate().defined()) {
                    count_expr_ops(def.predicate(), sa.ops, visited_lets);
                }

                // Collect all Halide Func and Image calls in this stage.
                const int max_let_nodes = (std::max)(1, dtune.small_let_unfold_max_nodes);
                std::vector<int64_t> root_ext_ests;
                root_ext_ests.reserve(node.root_bounds.size());
                for (const DimBound &rb : node.root_bounds) {
                    root_ext_ests.push_back(rb.extent_est);
                }
                sa.algebra = analyze_stage_definition(
                    node.name, f_args, root_ext_ests, def, sa.is_pure,
                    max_let_nodes, dtune.max_phase_lcm_period);
                std::vector<CollectedCallSite> call_sites;
                for (const Expr &v : def.values()) {
                    collect_stage_calls(v, call_sites, max_let_nodes);
                }
                for (const Expr &a : def.args()) {
                    collect_stage_calls(a, call_sites, max_let_nodes);
                }
                if (def.predicate().defined()) {
                    collect_stage_calls(def.predicate(), call_sites, max_let_nodes);
                }

                // Compute pure spatial parallelism product P_pure = prod_{d not in RDom} Extent(d)
                // and IR live-range SSA vector count (distinct Let bindings + distinct load sites + outputs).
                int64_t pure_par = 1;
                for (const DimBound &pdb : sa.pure_dims) {
                    pure_par = saturating_mul_i64(pure_par, std::max<int64_t>(1, pdb.extent_est));
                }
                sa.pure_parallelism_est = std::max<int64_t>(1, pure_par);

                std::set<std::string> distinct_loads;
                for (const CollectedCallSite &cs : call_sites) {
                    std::string sig = cs.target_name + "(";
                    for (size_t ai = 0; ai < cs.unfolded_args.size(); ++ai) {
                        if (ai > 0) {
                            sig += ",";
                        }
                        if (const auto *vi = cs.unfolded_args[ai].as<Variable>()) {
                            sig += vi->name;
                        } else if (auto ci = as_const_int(cs.unfolded_args[ai])) {
                            sig += std::to_string(*ci);
                        } else {
                            sig += "expr" + std::to_string(ai);
                        }
                    }
                    sig += ")";
                    distinct_loads.insert(std::move(sig));
                }
                const int live_est = static_cast<int>(def.values().size()) +
                                     static_cast<int>(std::min<size_t>(distinct_loads.size(), 8)) +
                                     static_cast<int>(std::min<size_t>(visited_lets.size() / 2, 4));
                sa.live_ssa_values = std::clamp(live_est, 2, 14);

                if (!sa.is_pure) {
                    analyze_update_stage_hazards_and_associativity(
                        i, def, f_args, rvar_set, call_sites, lookup_index, node, sa);
                }

                // Build interior point scope (for steady-state stencil span & decimation probing).
                auto make_point_scope = [&](int shift_dim, int64_t shift_amount) {
                    Scope<Interval> pt_scope;
                    pt_scope.set_containing_scope(&param_scope);
                    for (size_t d = 0; d < node.root_bounds.size(); ++d) {
                        const DimBound &db = node.root_bounds[d];
                        int64_t mid = db.min_est + std::max<int64_t>(0, db.extent_est / 2);
                        if (static_cast<int>(d) == shift_dim) {
                            mid += shift_amount;
                        }
                        Expr pe = clamp_i32_expr(mid);
                        pt_scope.push(db.var, Interval(pe, pe));
                    }
                    for (const DimBound &rv : sa.rvars) {
                        pt_scope.push(rv.var, Interval(clamp_i32_expr(rv.min_est),
                                                       clamp_i32_expr(rv.min_est + rv.extent_est - 1)));
                    }
                    return pt_scope;
                };

                auto boxes_at_point = [&](const Scope<Interval> &pt_scope) {
                    std::map<std::string, Box> res;
                    for (const Expr &v : def.values()) {
                        if (v.defined()) {
                            merge_box_map(res, boxes_required(v, pt_scope, func_val_bounds));
                        }
                    }
                    for (const Expr &a : def.args()) {
                        if (a.defined()) {
                            merge_box_map(res, boxes_required(a, pt_scope, func_val_bounds));
                        }
                    }
                    return res;
                };

                std::map<std::string, Box> base_pt_boxes = boxes_at_point(make_point_scope(-1, 0));
                const bool can_probe_x = (node.root_bounds.size() >= 1 && node.root_bounds[0].extent_est >= 32);
                const bool can_probe_y = (node.root_bounds.size() >= 2 && node.root_bounds[1].extent_est >= 32);
                std::map<std::string, Box> shift_x_boxes =
                    can_probe_x ? boxes_at_point(make_point_scope(0, 8)) : std::map<std::string, Box>{};
                std::map<std::string, Box> shift_y_boxes =
                    can_probe_y ? boxes_at_point(make_point_scope(1, 8)) : std::map<std::string, Box>{};

                // Extension 3 (Symbolic Finite-Difference Sublinear Probe): evaluate required boxes over
                // interior windows `W1 = 32` and `W2 = 128` to detect sublinear real-valued resampling
                // (e.g., `cast<int>(floor(x / scale))`) missed by integer division syntax matching.
                auto make_window_scope = [&](int win_dim, int64_t win_ext) {
                    Scope<Interval> w_scope;
                    w_scope.set_containing_scope(&param_scope);
                    for (size_t d = 0; d < node.root_bounds.size(); ++d) {
                        const DimBound &db = node.root_bounds[d];
                        int64_t lo = db.min_est + std::max<int64_t>(0, (db.extent_est - win_ext) / 2);
                        int64_t hi = (static_cast<int>(d) == win_dim) ? (lo + win_ext - 1) : lo;
                        w_scope.push(db.var, Interval(clamp_i32_expr(lo), clamp_i32_expr(hi)));
                    }
                    for (const DimBound &rv : sa.rvars) {
                        w_scope.push(rv.var, Interval(clamp_i32_expr(rv.min_est),
                                                      clamp_i32_expr(rv.min_est + rv.extent_est - 1)));
                    }
                    return w_scope;
                };
                const bool can_probe_win_x = (node.root_bounds.size() >= 1 && node.root_bounds[0].extent_est >= 192);
                const bool can_probe_win_y = (node.root_bounds.size() >= 2 && node.root_bounds[1].extent_est >= 192);
                std::map<std::string, Box> win32_x_boxes =
                    can_probe_win_x ? boxes_at_point(make_window_scope(0, 32)) : std::map<std::string, Box>{};
                std::map<std::string, Box> win128_x_boxes =
                    can_probe_win_x ? boxes_at_point(make_window_scope(0, 128)) : std::map<std::string, Box>{};
                std::map<std::string, Box> win32_y_boxes =
                    can_probe_win_y ? boxes_at_point(make_window_scope(1, 32)) : std::map<std::string, Box>{};
                std::map<std::string, Box> win128_y_boxes =
                    can_probe_win_y ? boxes_at_point(make_window_scope(1, 128)) : std::map<std::string, Box>{};

                // Group call sites by target (both Halide Funcs and Image inputs for motif detection).
                struct TargetCallGroup {
                    std::string name;
                    Call::CallType call_type = Call::Halide;
                    int prod_idx = -1;
                    std::vector<const CollectedCallSite *> sites;
                };
                std::vector<TargetCallGroup> groups;
                std::map<std::string, size_t> group_map;

                for (const CollectedCallSite &cs : call_sites) {
                    int prod_idx = -1;
                    if (cs.call_type == Call::Halide) {
                        auto pit = lookup_index.find(cs.target_name);
                        if (pit == lookup_index.end() || pit->second == i) {
                            continue;  // Ignore self-calls here.
                        }
                        prod_idx = pit->second;
                    }
                    std::string key = (cs.call_type == Call::Halide ? "F:" : "I:") +
                                      (prod_idx >= 0 ? dag.nodes[prod_idx].name : cs.target_name);
                    auto git = group_map.find(key);
                    if (git == group_map.end()) {
                        group_map[key] = groups.size();
                        TargetCallGroup g;
                        g.name = prod_idx >= 0 ? dag.nodes[prod_idx].name : cs.target_name;
                        g.call_type = cs.call_type;
                        g.prod_idx = prod_idx;
                        g.sites.push_back(&cs);
                        groups.push_back(std::move(g));
                    } else {
                        groups[git->second].sites.push_back(&cs);
                    }
                }

                // Track stride-1 vote per pure dim for symbolic d* discovery.
                std::vector<int> stride1_votes(sa.pure_dims.size(), 0);
                if (!sa.pure_dims.empty() && !def.args().empty()) {
                    int store_stride1_arg = 0;
                    if (!fn.output_buffers().empty() && fn.output_buffers()[0].dimensions() >= 1) {
                        const Parameter &ob = fn.output_buffers()[0];
                        for (int od = 0; od < ob.dimensions(); ++od) {
                            auto sd = try_eval_const_i64(ob.stride_constraint(od));
                            if (sd && *sd == 1) {
                                store_stride1_arg = od;
                                break;
                            }
                        }
                    }
                    if (store_stride1_arg < static_cast<int>(def.args().size())) {
                        if (const auto *lhs_s1 = def.args()[store_stride1_arg].as<Variable>()) {
                            for (size_t di = 0; di < sa.pure_dims.size(); ++di) {
                                if (sa.pure_dims[di].var == lhs_s1->name && sa.pure_dims[di].extent_est > 4) {
                                    stride1_votes[di] += 2;
                                }
                            }
                        }
                    }
                }

                for (const TargetCallGroup &grp : groups) {
                    int pdims = grp.prod_idx >= 0 ?
                                    dag.nodes[grp.prod_idx].func.dimensions() :
                                    static_cast<int>(grp.sites.front()->unfolded_args.size());
                    EdgeFootprint ef;
                    ef.producer_name = grp.name;
                    ef.consumer_name = node.name;
                    ef.consumer_stage = s;
                    ef.call_site_count = (std::max)(1, static_cast<int>(grp.sites.size()));
                    ef.stencil_span_per_dim.assign(std::max(0, pdims), 1);

                    bool dec_x = false;
                    bool dec_y = false;
                    bool up_x = false;
                    bool up_y = false;

                    for (const CollectedCallSite *cs : grp.sites) {
                        if (cs->any_arg_has_load) {
                            ef.has_data_dependent_gather = true;
                        }
                        if (!rvar_set.empty()) {
                            for (size_t pd_i = 0; pd_i < cs->unfolded_args.size(); ++pd_i) {
                                LinearCoordPattern rpat = match_linear_coord(cs->unfolded_args[pd_i], rvar_set);
                                if (rpat.matched && !expr_uses_any_var(cs->unfolded_args[pd_i], pure_var_set)) {
                                    ef.binds_rvar_to_pure_dim = true;
                                }
                            }
                        }
                    }
                    record_gather_dims(grp.sites, pdims, ef);
                    {
                        std::vector<std::string> stage_pure_names;
                        stage_pure_names.reserve(sa.pure_dims.size());
                        for (const DimBound &pd_b : sa.pure_dims) {
                            stage_pure_names.push_back(pd_b.var);
                        }
                        std::vector<std::string> stage_rvar_names;
                        stage_rvar_names.reserve(sa.rvars.size());
                        for (const DimBound &rv_b : sa.rvars) {
                            stage_rvar_names.push_back(rv_b.var);
                        }
                        std::vector<std::vector<Expr>> site_arg_lists;
                        site_arg_lists.reserve(grp.sites.size());
                        for (const CollectedCallSite *cs : grp.sites) {
                            site_arg_lists.push_back(cs->unfolded_args);
                        }
                        std::vector<int64_t> prod_exts;
                        if (grp.prod_idx >= 0) {
                            for (const DimBound &pb : dag.nodes[grp.prod_idx].root_bounds) {
                                prod_exts.push_back(pb.extent_est);
                            }
                        }
                        ef.relation = analyze_multi_site_access(
                            stage_pure_names, stage_rvar_names, site_arg_lists, prod_exts, max_let_nodes);
                    }

                    // Syntactic offset/scale analysis across call sites.
                    int affine_spatial_dims = 0;
                    for (int pd = 0; pd < pdims; ++pd) {
                        int64_t min_off = std::numeric_limits<int64_t>::max();
                        int64_t max_off = std::numeric_limits<int64_t>::min();
                        std::string common_var;
                        bool all_matched_same_var = true;

                        for (const CollectedCallSite *cs : grp.sites) {
                            if (pd >= static_cast<int>(cs->unfolded_args.size())) {
                                all_matched_same_var = false;
                                continue;
                            }
                            LinearCoordPattern pat = match_linear_coord(cs->unfolded_args[pd], pure_var_set);
                            if (!pat.matched) {
                                all_matched_same_var = false;
                                continue;
                            }
                            if (common_var.empty()) {
                                common_var = pat.pure_var;
                            } else if (common_var != pat.pure_var) {
                                all_matched_same_var = false;
                            }
                            min_off = std::min(min_off, pat.const_offset);
                            max_off = std::max(max_off, pat.const_offset);

                            if (pat.mul_factor >= 2) {
                                ef.is_downsample = true;
                                ef.decimation_factor = std::max(ef.decimation_factor, pat.mul_factor);
                                ef.scale_num = std::max(ef.scale_num, pat.mul_factor);
                                if (!f_args.empty() && pat.pure_var == f_args[0]) {
                                    dec_x = true;
                                } else if (f_args.size() >= 2 && pat.pure_var == f_args[1]) {
                                    dec_y = true;
                                }
                            }
                            if (pat.div_factor >= 2) {
                                ef.is_upsample = true;
                                ef.decimation_factor = std::max(ef.decimation_factor, pat.div_factor);
                                ef.scale_den = std::max(ef.scale_den, pat.div_factor);
                                if (!f_args.empty() && pat.pure_var == f_args[0]) {
                                    up_x = true;
                                    if (pat.div_factor <= 64) {
                                        node.align_quantum_x = std::min(64, std::lcm(node.align_quantum_x, pat.div_factor));
                                    }
                                } else if (f_args.size() >= 2 && pat.pure_var == f_args[1]) {
                                    up_y = true;
                                    if (pat.div_factor <= 64) {
                                        node.align_quantum_y = std::min(64, std::lcm(node.align_quantum_y, pat.div_factor));
                                    }
                                }
                            }
                            // Symbolic Stride-1 & Transpose Discovery on producer's contiguous axis (pd == 0).
                            if (pd == 0 && pat.mul_factor == 1 && pat.div_factor == 1) {
                                for (size_t di = 0; di < sa.pure_dims.size(); ++di) {
                                    if (sa.pure_dims[di].var == pat.pure_var && sa.pure_dims[di].extent_est > 4) {
                                        stride1_votes[di] += 1;
                                    }
                                }
                                if (pdims >= 2 && f_args.size() >= 2 && pat.pure_var == f_args[1]) {
                                    sa.has_transposed_access = true;
                                }
                            }
                        }

                        if (all_matched_same_var && !common_var.empty() && max_off >= min_off) {
                            if (pd < 2) {
                                ++affine_spatial_dims;
                            }
                            int64_t span = max_off - min_off + 1;
                            if (span >= 1 && span <= 4096) {
                                ef.stencil_span_per_dim[pd] = std::max(ef.stencil_span_per_dim[pd], span);
                            }
                        }
                    }

                    // If a 3D+ producer has 1:1 affine spatial `(x, y)` coordinates and only selects
                    // sparsely along a level/channel axis `d >= 2` (e.g., `lPyramid(x, y, idx)` in
                    // `local_laplacian`), `(x, y)` strip/tile bounds remain local — do not force a
                    // full-volume `data_dependent_gather` root cut!
                    if (ef.has_data_dependent_gather && pdims >= 3 && affine_spatial_dims >= 2 &&
                        !ef.is_upsample && !ef.is_downsample) {
                        ef.has_data_dependent_gather = false;
                    }

                    // Interior-point boxes_required span and shift-ratio analysis.
                    auto b_it = base_pt_boxes.find(grp.name);
                    if (b_it != base_pt_boxes.end()) {
                        const Box &b0 = b_it->second;
                        int bounded_shifting_spatial_dims = 0;
                        for (int pd = 0; pd < pdims && static_cast<size_t>(pd) < b0.size(); ++pd) {
                            auto mn0 = try_eval_estimated_i64(b0[pd].min, param_scope, false);
                            auto mx0 = try_eval_estimated_i64(b0[pd].max, param_scope, true);
                            if (mn0 && mx0 && *mx0 >= *mn0) {
                                int64_t span = *mx0 - *mn0 + 1;
                                int64_t prod_ext = (grp.prod_idx >= 0 &&
                                                    pd < static_cast<int>(dag.nodes[grp.prod_idx].root_bounds.size())) ?
                                                       dag.nodes[grp.prod_idx].root_bounds[pd].extent_est :
                                                       4096;
                                bool shifts_locally = false;
                                auto check_shift = [&](const std::map<std::string, Box> &sboxes,
                                                       bool &dec_flag,
                                                       bool &up_flag) {
                                    auto sit = sboxes.find(grp.name);
                                    if (sit == sboxes.end() || static_cast<size_t>(pd) >= sit->second.size()) {
                                        return;
                                    }
                                    auto mns = try_eval_estimated_i64(sit->second[pd].min, param_scope, false);
                                    if (!mns) {
                                        return;
                                    }
                                    int64_t delta = std::abs(*mns - *mn0);
                                    if (delta > 0) {
                                        shifts_locally = true;
                                    }
                                    if (delta >= 16 && delta <= 512 && (delta % 8) == 0) {
                                        ef.is_downsample = true;
                                        ef.decimation_factor = std::max(ef.decimation_factor, static_cast<int>(delta / 8));
                                        dec_flag = true;
                                    } else if (delta >= 1 && delta <= 4 && (8 % delta) == 0) {
                                        ef.is_upsample = true;
                                        ef.decimation_factor = std::max(ef.decimation_factor, static_cast<int>(8 / delta));
                                        up_flag = true;
                                    }
                                };
                                if (can_probe_x) {
                                    check_shift(shift_x_boxes, dec_x, up_x);
                                }
                                if (can_probe_y) {
                                    check_shift(shift_y_boxes, dec_y, up_y);
                                }
                                if (pd < 2 && shifts_locally && span >= 1 && span <= 256 && span * 2 <= prod_ext) {
                                    ++bounded_shifting_spatial_dims;
                                    ef.stencil_span_per_dim[pd] = std::max(ef.stencil_span_per_dim[pd], span);
                                } else if (span >= 1 && span <= 4096 && !ef.has_data_dependent_gather) {
                                    ef.stencil_span_per_dim[pd] = std::max(ef.stencil_span_per_dim[pd], span);
                                }
                            }
                        }
                        if (ef.has_data_dependent_gather && pdims >= 3 && bounded_shifting_spatial_dims >= 2 &&
                            !ef.is_upsample && !ef.is_downsample) {
                            ef.has_data_dependent_gather = false;
                        }
                    }

                    // Extension 3: Finite-difference sublinear Jacobian test across `W1 = 32` and `W2 = 128`.
                    if (!ef.has_data_dependent_gather && !ef.is_downsample && !ef.is_upsample) {
                        auto probe_sublinear_dim = [&](int cons_dim,
                                                       const std::map<std::string, Box> &w32_map,
                                                       const std::map<std::string, Box> &w128_map,
                                                       bool &up_flag) {
                            if (cons_dim < 0 || static_cast<size_t>(cons_dim) >= f_args.size() ||
                                static_cast<size_t>(cons_dim) >= node.root_bounds.size()) {
                                return;
                            }
                            auto it32 = w32_map.find(grp.name);
                            auto it128 = w128_map.find(grp.name);
                            if (it32 == w32_map.end() || it128 == w128_map.end()) {
                                return;
                            }
                            const std::set<std::string> cvar_set{f_args[static_cast<size_t>(cons_dim)]};
                            const int64_t cons_ext = node.root_bounds[static_cast<size_t>(cons_dim)].extent_est;
                            for (int pd = 0; pd < pdims &&
                                             static_cast<size_t>(pd) < it32->second.size() &&
                                             static_cast<size_t>(pd) < it128->second.size();
                                 ++pd) {
                                bool dep_on_cons = false;
                                for (const CollectedCallSite *cs : grp.sites) {
                                    if (!cs->any_arg_has_load &&
                                        static_cast<size_t>(pd) < cs->unfolded_args.size() &&
                                        expr_uses_any_var(cs->unfolded_args[static_cast<size_t>(pd)], cvar_set)) {
                                        dep_on_cons = true;
                                        break;
                                    }
                                }
                                if (!dep_on_cons) {
                                    continue;
                                }
                                auto lo32 = try_eval_estimated_i64(it32->second[pd].min, param_scope, false);
                                auto hi32 = try_eval_estimated_i64(it32->second[pd].max, param_scope, true);
                                auto lo128 = try_eval_estimated_i64(it128->second[pd].min, param_scope, false);
                                auto hi128 = try_eval_estimated_i64(it128->second[pd].max, param_scope, true);
                                if (!lo32 || !hi32 || !lo128 || !hi128 || *hi32 < *lo32 || *hi128 < *lo128) {
                                    continue;
                                }
                                const int64_t s32 = *hi32 - *lo32 + 1;
                                const int64_t s128 = *hi128 - *lo128 + 1;
                                const int64_t delta_s = (std::max)(int64_t{0}, s128 - s32);
                                const int64_t prod_ext =
                                    (grp.prod_idx >= 0 &&
                                     pd < static_cast<int>(dag.nodes[grp.prod_idx].root_bounds.size())) ?
                                        dag.nodes[grp.prod_idx].root_bounds[pd].extent_est :
                                        cons_ext;
                                if (s32 >= 1 && s128 >= s32 && s128 < 96 &&
                                    static_cast<double>(delta_s) * dtune.sublinear_probe_max_growth_ratio <= 96.0 &&
                                    (grp.prod_idx < 0 || prod_ext * 2 <= cons_ext)) {
                                    const int ratio_q = (grp.prod_idx >= 0 && prod_ext >= 1) ?
                                                            static_cast<int>(cons_ext / prod_ext) :
                                                            static_cast<int>(96 / (std::max)(int64_t{1}, delta_s));
                                    const int est_q = std::clamp(ratio_q, 2, 256);
                                    ef.is_upsample = true;
                                    ef.decimation_factor = std::max(ef.decimation_factor, est_q);
                                    ef.scale_den = std::max(ef.scale_den, est_q);
                                    up_flag = true;
                                }
                            }
                        };
                        if (can_probe_win_x) {
                            probe_sublinear_dim(0, win32_x_boxes, win128_x_boxes, up_x);
                        }
                        if (can_probe_win_y) {
                            probe_sublinear_dim(1, win32_y_boxes, win128_y_boxes, up_y);
                        }
                    }

                    int wide_dims = 0;
                    for (int64_t sp : ef.stencil_span_per_dim) {
                        if (sp > 1) {
                            ++wide_dims;
                        }
                    }
                    ef.is_pointwise = (wide_dims == 0 && !ef.has_data_dependent_gather &&
                                       !ef.is_downsample && !ef.is_upsample);
                    if (wide_dims == 1 && !ef.has_data_dependent_gather) {
                        if (ef.stencil_span_per_dim.size() >= 1 && ef.stencil_span_per_dim[0] > 1) {
                            ef.is_separable_x = true;
                        } else if (ef.stencil_span_per_dim.size() >= 2 && ef.stencil_span_per_dim[1] > 1) {
                            ef.is_separable_y = true;
                        }
                    }

                    if (grp.call_type == Call::Halide && grp.prod_idx >= 0) {
                        FuncNode &prod_node = dag.nodes[grp.prod_idx];
                        if (ef.binds_rvar_to_pure_dim) {
                            sa.has_rvar_bound_producer = true;
                            bool only_raw_input_chain = prod_node.producers.empty();
                            if (!only_raw_input_chain && prod_node.producers.size() == 1) {
                                if (const FuncNode *gp = dag.find_node(prod_node.producers[0])) {
                                    only_raw_input_chain = gp->is_wrapper && gp->producers.empty();
                                }
                            }
                            const bool is_leaf_input_wrap =
                                only_raw_input_chain && prod_node.stages.size() == 1 &&
                                prod_node.stages[0].ops.total_alu_ops() <= 4;
                            if (!is_leaf_input_wrap) {
                                node.has_nonwrapper_rvar_producer = true;
                            }
                        }
                        if (std::find(node.producers.begin(), node.producers.end(), prod_node.name) ==
                            node.producers.end()) {
                            node.producers.push_back(prod_node.name);
                        }
                        if (std::find(prod_node.consumers.begin(), prod_node.consumers.end(), node.name) ==
                            prod_node.consumers.end()) {
                            prod_node.consumers.push_back(node.name);
                        }
                        node.incoming_edges.push_back(std::move(ef));
                        edge_decimates_xy[i].push_back({dec_x, dec_y});
                        edge_upsamples_xy[i].push_back({up_x, up_y});
                    }
                }

                extract_ast_phase_periods_and_min_bytes(
                    def, f_args, call_sites, dtune.max_phase_lcm_period, max_let_nodes,
                    node.phase_period_per_dim, node.min_ast_elem_bytes);
                analyze_stage_operand_reuse_matrix(
                    call_sites, pure_var_set, rvar_set, i, lookup_index, sa);
                if (sa.reuse_lane_dim >= 0 &&
                    static_cast<size_t>(sa.reuse_lane_dim) < stride1_votes.size()) {
                    stride1_votes[static_cast<size_t>(sa.reuse_lane_dim)] += 3;
                    node.preferred_reuse_lane_dim = sa.reuse_lane_dim;
                } else if (s == 0 && num_stages == 1 && sa.rvars.empty() && groups.size() == 1 &&
                           groups[0].call_type == Call::Halide && groups[0].prod_idx >= 0) {
                    const FuncNode &pnode = dag.nodes[groups[0].prod_idx];
                    if (pnode.has_nonwrapper_rvar_producer) {
                        node.has_nonwrapper_rvar_producer = true;
                    }
                    if (pnode.preferred_reuse_lane_dim >= 0 &&
                        static_cast<size_t>(pnode.preferred_reuse_lane_dim) <
                            groups[0].sites.front()->unfolded_args.size()) {
                        LinearCoordPattern lpat = match_linear_coord(
                            groups[0].sites.front()->unfolded_args[pnode.preferred_reuse_lane_dim],
                            pure_var_set);
                        if (lpat.matched && lpat.mul_factor == 1 && lpat.div_factor == 1) {
                            for (size_t di = 0; di < sa.pure_dims.size(); ++di) {
                                if (sa.pure_dims[di].var == lpat.pure_var &&
                                    sa.pure_dims[di].extent_est >= 8) {
                                    node.preferred_reuse_lane_dim = static_cast<int>(di);
                                    break;
                                }
                            }
                        }
                    }
                }

                int best_s1_dim = 0;
                int best_s1_votes = -1;
                for (size_t di = 0; di < stride1_votes.size(); ++di) {
                    if (stride1_votes[di] > best_s1_votes) {
                        best_s1_votes = stride1_votes[di];
                        best_s1_dim = static_cast<int>(di);
                    }
                }
                sa.preferred_stride1_dim = best_s1_dim;
                if (!sa.is_pure && !sa.rvars.empty() && !sa.pure_dims.empty()) {
                    const size_t s1_idx = (best_s1_dim >= 0 &&
                                           static_cast<size_t>(best_s1_dim) < sa.pure_dims.size()) ?
                                              static_cast<size_t>(best_s1_dim) :
                                              size_t{0};
                    sa.has_pure_invariant_rvar_control = detect_pure_invariant_rvar_control(
                        def, rvar_set, sa.pure_dims[s1_idx].var, max_let_nodes);
                    sa.rvar_mux_branch_factor = detect_rvar_mux_branch_factor(
                        def, rvar_set, pure_var_set, max_let_nodes);
                }
                if (s == 0 && num_stages == 1) {
                    node.has_boundary_clamp_select =
                        detect_boundary_clamp_select(def, pure_var_set, max_let_nodes);
                }

                node.stages.push_back(std::move(sa));
            }
        }

        // Propagate contraction reuse-lane axis across 1-to-1 pointwise epilogues (`relu`, `output`)
        // even when the epilogue also references a broadcast scalar/bias (`incoming_edges.size() > 1`).
        if (node.preferred_reuse_lane_dim < 0 && node.stages.size() == 1 &&
            node.stages[0].rvars.empty()) {
            for (const EdgeFootprint &ef : node.incoming_edges) {
                if (!ef.is_pointwise) continue;
                auto pit = dag.name_to_index.find(ef.producer_name);
                if (pit != dag.name_to_index.end()) {
                    const FuncNode &pn = dag.nodes[pit->second];
                    if (pn.preferred_reuse_lane_dim >= 0 &&
                        pn.root_bounds.size() == node.root_bounds.size()) {
                        node.preferred_reuse_lane_dim = pn.preferred_reuse_lane_dim;
                        break;
                    }
                }
            }
        }

        // Propagate pyramid octave from producers in topological order.
        int best_ox = 0;
        int best_oy = 0;
        bool has_spatial_edge = false;
        for (size_t e_idx = 0; e_idx < node.incoming_edges.size(); ++e_idx) {
            const EdgeFootprint &ef = node.incoming_edges[e_idx];
            auto pit = dag.name_to_index.find(ef.producer_name);
            if (pit == dag.name_to_index.end()) {
                continue;
            }
            if (ef.has_data_dependent_gather && !ef.is_downsample && !ef.is_upsample) {
                continue;
            }
            has_spatial_edge = true;
            auto [pox, poy] = node_octaves_xy[pit->second];
            int step = std::max(1, int_log2_floor(std::max(2, ef.decimation_factor)));
            auto [dec_x, dec_y] = edge_decimates_xy[i][e_idx];
            auto [up_x, up_y] = edge_upsamples_xy[i][e_idx];

            int nox = pox;
            int noy = poy;
            if (ef.is_downsample) {
                if (dec_x || (!dec_x && !dec_y)) {
                    nox += step;
                }
                if (dec_y || (!dec_x && !dec_y)) {
                    noy += step;
                }
            } else if (ef.is_upsample) {
                if (up_x || (!up_x && !up_y)) {
                    nox = std::max(0, nox - step);
                }
                if (up_y || (!up_x && !up_y)) {
                    noy = std::max(0, noy - step);
                }
            }
            if (std::max(nox, noy) > std::max(best_ox, best_oy) ||
                (std::max(nox, noy) == std::max(best_ox, best_oy) && (nox + noy) > (best_ox + best_oy))) {
                best_ox = nox;
                best_oy = noy;
            }
        }
        if (has_spatial_edge) {
            node_octaves_xy[i] = {best_ox, best_oy};
        }
        if (!node.phase_period_per_dim.empty() && node.phase_period_per_dim[0] > 1) {
            node.align_quantum_x = std::min(64, std::lcm(node.align_quantum_x, node.phase_period_per_dim[0]));
        }
        if (node.phase_period_per_dim.size() >= 2 && node.phase_period_per_dim[1] > 1) {
            node.align_quantum_y = std::min(64, std::lcm(node.align_quantum_y, node.phase_period_per_dim[1]));
        }
        node.pyramid_octave = std::max(node_octaves_xy[i].first, node_octaves_xy[i].second);
        dag.max_pyramid_depth = std::max(dag.max_pyramid_depth, node.pyramid_octave);
    }

    mark_round_up_safe_funcs(param_scope, func_val_bounds, dag);

    // Record scalar parameters and buffer `.extent.` symbols that govern loop trip counts,
    // coordinate divisions/moduli, or predicates so `GuardSynthesizer` never traverses ASTs.
    {
        auto record_var = [&](const Variable *v) {
            if (!v || !v->param.defined()) {
                return;
            }
            if (!v->param.is_buffer()) {
                if (v->type.is_int() || v->type.is_uint()) {
                    dag.structural_scalar_params.insert(v->param.name());
                }
                return;
            }
            const std::string &pname = v->param.name();
            const std::string ext_prefix = pname + ".extent.";
            if (v->name.rfind(ext_prefix, 0) == 0) {
                const int d = std::atoi(v->name.c_str() + ext_prefix.size());
                if (d >= 0 && d < v->param.dimensions()) {
                    dag.structural_buffer_dims.emplace(pname, d);
                }
            }
        };
        auto scan_expr = [&](const Expr &root, bool in_rdom_or_div) {
            if (!root.defined()) {
                return;
            }
            std::unordered_set<const IRNode *> visited;
            visit_with(
                root,
                [&](auto *, const Variable *op) {
                    if (in_rdom_or_div) {
                        record_var(op);
                    }
                },
                [&](auto *self, const Div *op) {
                    if (!visited.insert(op).second) return;
                    visit_with(op->b, [&](auto *, const Variable *v) { record_var(v); });
                    self->visit_base(op);
                },
                [&](auto *self, const Mod *op) {
                    if (!visited.insert(op).second) return;
                    visit_with(op->b, [&](auto *, const Variable *v) { record_var(v); });
                    self->visit_base(op);
                },
                [&](auto *self, const Let *op) {
                    if (!visited.insert(op).second) return;
                    self->visit_base(op);
                });
        };
        for (const FuncNode &fn : dag.nodes) {
            if (!fn.func.get_contents().defined() || fn.is_extern) {
                continue;
            }
            auto scan_def = [&](const Definition &def) {
                if (!def.defined()) return;
                for (const ReductionVariable &rv : def.schedule().rvars()) {
                    scan_expr(rv.min, true);
                    scan_expr(rv.extent, true);
                }
                for (const Expr &v : def.values()) {
                    scan_expr(v, false);
                }
                for (const Expr &a : def.args()) {
                    scan_expr(a, false);
                }
                if (def.predicate().defined()) {
                    scan_expr(def.predicate(), true);
                }
            };
            scan_def(fn.func.definition());
            for (const Definition &u : fn.func.updates()) {
                scan_def(u);
            }
        }
    }

    return dag;
}

void partition_for_hardware(const Target &target,
                            const HardwareProfile &hw,
                            const TuningConfig &tuning,
                            FuncGraphInfo &dag) {
    dag.subgraphs.clear();
    for (FuncNode &node : dag.nodes) {
        node.is_structural_cut = false;
        node.cut_reason.clear();
        node.subgraph_id = 0;
        node.has_slice_independent_pyramid = false;
        node.prefer_inline = false;
        node.recompute_ns = 0.0;
        node.materialize_ns = 0.0;
    }

    mark_structural_cut_nodes(target, hw, tuning, dag);
    mark_cheaper_to_recompute(target, hw, dag);
    partition_func_graph_into_subgraphs(tuning, dag);

    aslog(1) << "ProfileGuided: DAG analyzed (" << dag.nodes.size() << " funcs, "
             << dag.subgraphs.size() << " subgraphs, max_pyramid_depth="
             << dag.max_pyramid_depth << ")\n";
}

namespace {

// `memo` caches the composed relation from the fixed `producer_idx` to each visited consumer, so
// diamond-shaped paths are composed once per node instead of once per path.
AccessRelation compose_effective_edge_relation_memo(const FuncGraphInfo &dag,
                                                    int producer_idx,
                                                    int consumer_idx,
                                                    std::unordered_map<int, AccessRelation> &memo) {
    if (auto it = memo.find(consumer_idx); it != memo.end()) {
        return it->second;
    }
    const FuncNode &pnode = dag.nodes[producer_idx];
    const FuncNode &cnode = dag.nodes[consumer_idx];
    std::optional<AccessRelation> accumulated;

    for (const EdgeFootprint &ef : cnode.incoming_edges) {
        if (ef.producer_name == pnode.name) {
            accumulated = accumulated.has_value() ?
                              AccessRelation::unify(*accumulated, ef.relation) :
                              ef.relation;
            continue;
        }
        auto mid_it = dag.name_to_index.find(ef.producer_name);
        if (mid_it == dag.name_to_index.end() || mid_it->second <= producer_idx ||
            mid_it->second >= consumer_idx) {
            continue;
        }
        AccessRelation upstream = compose_effective_edge_relation_memo(dag, producer_idx, mid_it->second, memo);
        if (!upstream.dims.empty()) {
            AccessRelation path_rel = AccessRelation::compose(upstream, ef.relation);
            accumulated = accumulated.has_value() ?
                              AccessRelation::unify(*accumulated, path_rel) :
                              std::move(path_rel);
        }
    }

    AccessRelation result = accumulated.value_or(AccessRelation{});
    memo.emplace(consumer_idx, result);
    return result;
}

}  // namespace

AccessRelation compose_effective_edge_relation(const FuncGraphInfo &dag,
                                               int producer_idx,
                                               int consumer_idx) {
    const int n = static_cast<int>(dag.nodes.size());
    if (producer_idx < 0 || producer_idx >= n || consumer_idx < 0 || consumer_idx >= n) {
        return AccessRelation{};
    }
    if (producer_idx == consumer_idx) {
        return AccessRelation::identity(static_cast<int>(dag.nodes[producer_idx].root_bounds.size()));
    }
    std::unordered_map<int, AccessRelation> memo;
    return compose_effective_edge_relation_memo(dag, producer_idx, consumer_idx, memo);
}

FuncGraphInfo analyze_func_graph(const Pipeline &pipeline,
                                 const Target &target,
                                 const HardwareProfile &hw,
                                 const TuningConfig &tuning) {
    FuncGraphInfo dag = analyze_program_graph(pipeline, tuning.func_graph);
    partition_for_hardware(target, hw, tuning, dag);
    return dag;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
