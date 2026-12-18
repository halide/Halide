#include "analysis/Analyzer.h"

#include "analysis/Algebra.h"
#include "analysis/Fusion.h"
#include "analysis/Recompute.h"
#include "util/SaturatingMath.h"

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
// Extent assumed for an RVar whose extent cannot be estimated.
constexpr int64_t kDefaultRVarExtent = 16;
// Largest stencil span recorded per producer dim.
constexpr int64_t kMaxStencilSpan = 4096;
// Producer extent assumed for Image inputs and dims without a root bound.
constexpr int64_t kUnknownProducerExtent = 4096;
// Alignment quanta (`align_quantum_x/y`) are capped at this many points.
constexpr int kMaxAlignQuantum = 64;
// RVar-controlled branch fanout is capped at this many branches.
constexpr int kMaxRVarMuxFanout = 16;
// A reuse lane must span at least this many points.
constexpr int64_t kMinReuseLaneExtent = 8;

// Interior probes of a stage's required boxes (see `compute_probe_boxes`): the shift applied to
// the domain midpoint and the minimum extent to probe it, and the narrow / wide windows of the
// sublinear probe with their minimum extent and the largest producer span it accepts.
constexpr int64_t kShiftProbeOffset = 8;
constexpr int64_t kMinShiftProbeExtent = 32;
constexpr int64_t kNarrowProbeWindow = 32;
constexpr int64_t kWideProbeWindow = 128;
constexpr int64_t kMinWindowProbeExtent = 192;
constexpr int64_t kSublinearMaxSpan = 96;

Expr clamp_i32_expr(int64_t v) {
    int64_t c = std::clamp(v, -kMaxScopeI32, kMaxScopeI32);
    return Expr(static_cast<int32_t>(c));
}

// Binds `var` to `[min, min + extent - 1]` (clamped to the int32 scope range).
void push_dim_interval(Scope<Interval> &scope, const std::string &var, int64_t min, int64_t extent) {
    scope.push(var, Interval(clamp_i32_expr(min), clamp_i32_expr(min + extent - 1)));
}

void push_rvar_scope(Scope<Interval> &scope, const std::vector<DimBound> &rvars) {
    for (const DimBound &rv : rvars) {
        push_dim_interval(scope, rv.var, rv.min_est, rv.extent_est);
    }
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

struct ActiveEstimateSubs {
    std::map<std::string, Expr> owned;
    const std::map<std::string, Expr> *ptr = nullptr;

    const std::map<std::string, Expr> &get() const {
        return ptr != nullptr ? *ptr : owned;
    }

    bool empty() const {
        return get().empty();
    }

    Expr apply_and_simplify(const Expr &e) const {
        if (!e.defined() || empty()) {
            return e;
        }
        return substitute_argument_estimates_safe(get(), e, /*simplify_if_changed=*/true);
    }
};

ActiveEstimateSubs make_active_estimate_subs(
    const std::map<std::string, Expr> &estimate_subs,
    const std::vector<std::string> &pure_args,
    const Definition *def = nullptr) {
    ActiveEstimateSubs out;
    if (estimate_subs.empty()) {
        out.ptr = &estimate_subs;
        return out;
    }
    bool any_collision = false;
    for (const std::string &a : pure_args) {
        if (estimate_subs.find(a) != estimate_subs.end()) {
            any_collision = true;
            break;
        }
    }
    if (!any_collision && def != nullptr && def->defined()) {
        for (const ReductionVariable &rv : def->schedule().rvars()) {
            if (estimate_subs.find(rv.var) != estimate_subs.end()) {
                any_collision = true;
                break;
            }
        }
    }
    if (!any_collision) {
        out.ptr = &estimate_subs;
        return out;
    }
    out.owned = estimate_subs;
    for (const std::string &a : pure_args) {
        out.owned.erase(a);
    }
    if (def != nullptr && def->defined()) {
        for (const ReductionVariable &rv : def->schedule().rvars()) {
            out.owned.erase(rv.var);
        }
    }
    return out;
}

std::optional<int64_t> try_eval_estimated_i64(
    const Expr &e,
    const Scope<Interval> &scope,
    bool take_upper,
    const std::map<std::string, Expr> *estimate_subs = nullptr) {
    if (!e.defined()) {
        return std::nullopt;
    }
    Expr sub_e = (estimate_subs != nullptr && !estimate_subs->empty()) ?
                     substitute_argument_estimates_safe(*estimate_subs, e, /*simplify_if_changed=*/true) :
                     e;
    Expr s = substitute_var_estimates(sub_e);
    if (auto v = try_eval_const_i64(s)) {
        return v;
    }
    Interval iv = bounds_of_expr_in_scope(s, scope);
    Expr target_bound = take_upper ? iv.max : iv.min;
    if (!target_bound.defined()) {
        return std::nullopt;
    }
    Expr sub_b = (estimate_subs != nullptr && !estimate_subs->empty()) ?
                     substitute_argument_estimates_safe(*estimate_subs, target_bound, /*simplify_if_changed=*/true) :
                     target_bound;
    return try_eval_const_i64(substitute_var_estimates(sub_b));
}

bool is_channel_dim_name(const std::string &var) {
    return var == "c" || var == "channel" || var == "channels" || var == "ch" || var == "rgb";
}

int64_t default_extent_for_dim(const std::string &var,
                               int dim_idx,
                               int total_dims,
                               const FuncGraphConfig &dtune) {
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
                                      const FuncGraphConfig &dtune,
                                      const std::map<std::string, Expr> &estimate_subs) {
    Scope<Interval> scope;
    Stmt req_stmt = requirements.empty() ? Stmt() : Block::make(requirements);
    std::vector<InferredArgument> inferred = Halide::Internal::infer_arguments(req_stmt, outputs);

    // Bind scalar parameters first so buffer constraints/estimates referencing scalar Params resolve.
    for (const InferredArgument &ia : inferred) {
        if (ia.arg.name == "__user_context" || !ia.param.defined() || ia.param.is_buffer()) {
            continue;
        }
        const Parameter &p = ia.param;
        if (auto it = estimate_subs.find(p.name()); it != estimate_subs.end() && it->second.defined()) {
            scope.push(p.name(), Interval(it->second, it->second));
        } else {
            scope.push(p.name(), make_scalar_param_interval(p));
        }
    }

    for (const InferredArgument &ia : inferred) {
        if (ia.arg.name == "__user_context") {
            continue;
        }
        if (ia.param.defined()) {
            const Parameter &p = ia.param;
            if (!p.is_buffer()) {
                continue;
            }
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
                    if (auto cm = try_eval_estimated_i64(p.min_constraint(d), scope, false, &estimate_subs)) {
                        min_v = *cm;
                    } else if (auto em = try_eval_estimated_i64(p.min_constraint_estimate(d), scope, false, &estimate_subs)) {
                        min_v = *em;
                    }
                    if (auto ce = try_eval_estimated_i64(p.extent_constraint(d), scope, true, &estimate_subs)) {
                        ext_v = std::max<int64_t>(1, *ce);
                    } else if (auto ee = try_eval_estimated_i64(p.extent_constraint_estimate(d), scope, true, &estimate_subs)) {
                        ext_v = std::max<int64_t>(1, *ee);
                    }
                }
                Expr min_e = clamp_i32_expr(min_v);
                Expr ext_e = clamp_i32_expr(std::max<int64_t>(1, ext_v));
                scope.push(p.name() + ".min." + std::to_string(d), Interval(min_e, min_e));
                scope.push(p.name() + ".extent." + std::to_string(d), Interval(ext_e, ext_e));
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

// Refines `base_fb` with `estimate_subs` (and extracts finite integer intervals on pure integer
// Funcs such as clamped sample-offset tables even when `order.size() > max_dag_nodes`), writing
// constant-only integer value bounds to `const_int_fb_out` for `Dataflow` box queries.
FuncValueBounds build_estimated_func_value_bounds(const std::vector<std::string> &order,
                                                  const std::map<std::string, Function> &env,
                                                  const FuncValueBounds &base_fb,
                                                  const std::map<std::string, Expr> &estimate_subs,
                                                  FuncValueBounds &const_int_fb_out) {
    const_int_fb_out.clear();
    if (estimate_subs.empty()) {
        return base_fb;
    }

    FuncValueBounds est_fb = base_fb;
    for (auto &[key, iv] : est_fb) {
        if (iv.has_lower_bound()) {
            iv.min = substitute_argument_estimates_safe(estimate_subs, iv.min, /*simplify_if_changed=*/true);
        }
        if (iv.has_upper_bound()) {
            iv.max = substitute_argument_estimates_safe(estimate_subs, iv.max, /*simplify_if_changed=*/true);
        }
        auto lo = iv.has_lower_bound() ? try_eval_const_i64(iv.min) : std::nullopt;
        auto hi = iv.has_upper_bound() ? try_eval_const_i64(iv.max) : std::nullopt;
        if (lo && hi && *hi >= *lo && *lo >= -kMaxScopeI32 && *hi <= kMaxScopeI32) {
            Type val_t = iv.min.type().element_of();
            const_int_fb_out[key] = Interval(simplify(cast(val_t, clamp_i32_expr(*lo))),
                                             simplify(cast(val_t, clamp_i32_expr(*hi))));
        }
    }

    for (const std::string &fname : order) {
        auto it = env.find(fname);
        if (it == env.end()) {
            continue;
        }
        const Function &f = it->second;
        if (!f.is_pure() || f.has_extern_definition() || !f.definition().specializations().empty()) {
            continue;
        }
        const auto &types = f.output_types();
        const auto &vals = f.definition().values();
        bool any_int_output = false;
        for (size_t j = 0; j < types.size() && j < vals.size(); ++j) {
            Type t = types[j].element_of();
            if ((t.is_int() || t.is_uint()) && !t.is_handle() &&
                const_int_fb_out.find({f.name(), static_cast<int>(j)}) == const_int_fb_out.end()) {
                any_int_output = true;
                break;
            }
        }
        if (!any_int_output) {
            continue;
        }
        Scope<Interval> arg_scope;
        for (const std::string &a : f.args()) {
            arg_scope.push(a, Interval::everything());
        }
        ActiveEstimateSubs f_subs = make_active_estimate_subs(estimate_subs, f.args(), &f.definition());
        for (size_t j = 0; j < types.size() && j < vals.size(); ++j) {
            Type t = types[j].element_of();
            std::pair<std::string, int> key{f.name(), static_cast<int>(j)};
            if ((!t.is_int() && !t.is_uint()) || t.is_handle() ||
                const_int_fb_out.find(key) != const_int_fb_out.end() || !vals[j].defined()) {
                continue;
            }
            Expr v_est = f_subs.apply_and_simplify(vals[j]);
            Interval iv = bounds_of_expr_in_scope(v_est, arg_scope, const_int_fb_out);
            auto lo = iv.has_lower_bound() ? try_eval_const_i64(iv.min) : std::nullopt;
            auto hi = iv.has_upper_bound() ? try_eval_const_i64(iv.max) : std::nullopt;
            if (lo && hi && *hi >= *lo && *lo >= -kMaxScopeI32 && *hi <= kMaxScopeI32) {
                Interval tight(simplify(cast(t, clamp_i32_expr(*lo))),
                               simplify(cast(t, clamp_i32_expr(*hi))));
                est_fb[key] = tight;
                const_int_fb_out[key] = tight;
            }
        }
    }
    return est_fb;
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
                if (is_transcendental_name(op->name)) {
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

// Maximum branch fanout (capped at `kMaxRVarMuxFanout`) of `Select` chains, `mux` calls, or an `RDom::where`
// predicate controlled only by RVars (not pure vars). Unrolling a constant RVar over an M-way
// branch lets `Simplify` fold away M - 1 inactive branches per iteration.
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
                    max_branches = (std::min)(kMaxRVarMuxFanout, chain);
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
                        max_branches = (std::min)(kMaxRVarMuxFanout, m);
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
        bool has_user_specs = fn.has_pure_definition() && !fn.definition().specializations().empty();
        for (int u = 0; !has_user_specs && u < static_cast<int>(fn.updates().size()); ++u) {
            has_user_specs = !fn.update(u).specializations().empty();
        }
        node.has_user_specializations = has_user_specs;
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

// A dimension's min / extent as resolved so far by the `resolve_func_dim_bound` cascade, and
// whether each came from a constant.
struct PartialDimBound {
    std::optional<int64_t> min;
    std::optional<int64_t> extent;
    bool min_is_const = false;
    bool extent_is_const = false;

    bool complete() const {
        return min && extent;
    }
};

// Explicit `Func::bound()` on `var`.
void bound_from_schedule(const Function &fn,
                         const std::string &var,
                         const Scope<Interval> &param_scope,
                         const std::map<std::string, Expr> &estimate_subs,
                         PartialDimBound &b) {
    const auto &sched_bounds = fn.schedule().bounds();
    auto sb_it = sched_bounds.find(var);
    if (sb_it == sched_bounds.end()) {
        return;
    }
    if (auto cm = try_eval_const_i64(sb_it->second.min)) {
        b.min = *cm;
        b.min_is_const = true;
    } else if (auto em = try_eval_estimated_i64(sb_it->second.min, param_scope, false, &estimate_subs)) {
        b.min = *em;
    }
    if (auto ce = try_eval_const_i64(sb_it->second.extent)) {
        b.extent = std::max<int64_t>(1, *ce);
        b.extent_is_const = true;
    } else if (auto ee = try_eval_estimated_i64(sb_it->second.extent, param_scope, true, &estimate_subs)) {
        b.extent = std::max<int64_t>(1, *ee);
    }
}

// The output buffer's bound buffer (which overrides everything) or its min / extent constraints.
void bound_from_output_buffer(const Function &fn,
                              int d,
                              const Scope<Interval> &param_scope,
                              const std::map<std::string, Expr> &estimate_subs,
                              PartialDimBound &b) {
    const auto &out_bufs = fn.output_buffers();
    if (out_bufs.empty() || d >= out_bufs[0].dimensions()) {
        return;
    }
    const Parameter &ob = out_bufs[0];
    if (ob.buffer().defined()) {
        b.min = ob.buffer().dim(d).min();
        b.extent = std::max<int64_t>(1, ob.buffer().dim(d).extent());
        b.min_is_const = true;
        b.extent_is_const = true;
        return;
    }
    if (!b.min) {
        if (auto cm = try_eval_const_i64(ob.min_constraint(d))) {
            b.min = *cm;
            b.min_is_const = true;
        } else {
            b.min = try_eval_estimated_i64(ob.min_constraint(d), param_scope, false, &estimate_subs);
        }
    }
    if (!b.extent) {
        if (auto ce = try_eval_const_i64(ob.extent_constraint(d))) {
            b.extent = std::max<int64_t>(1, *ce);
            b.extent_is_const = true;
        } else if (auto ee = try_eval_estimated_i64(ob.extent_constraint(d), param_scope, true, &estimate_subs)) {
            b.extent = std::max<int64_t>(1, *ee);
        }
    }
}

// `Func::set_estimate()` on `var` (latest first), then the output buffer's estimate constraints.
void bound_from_estimates(const Function &fn,
                          const std::string &var,
                          int d,
                          const Scope<Interval> &param_scope,
                          const std::map<std::string, Expr> &estimate_subs,
                          PartialDimBound &b) {
    const auto &sched_estimates = fn.schedule().estimates();
    for (int e_idx = static_cast<int>(sched_estimates.size()) - 1; e_idx >= 0; --e_idx) {
        if (sched_estimates[e_idx].var != var) {
            continue;
        }
        if (!b.min && sched_estimates[e_idx].min.defined()) {
            b.min = try_eval_estimated_i64(sched_estimates[e_idx].min, param_scope, false, &estimate_subs);
        }
        if (!b.extent && sched_estimates[e_idx].extent.defined()) {
            if (auto ee = try_eval_estimated_i64(sched_estimates[e_idx].extent, param_scope, true, &estimate_subs)) {
                b.extent = std::max<int64_t>(1, *ee);
            }
        }
        if (b.complete()) {
            break;
        }
    }
    const auto &out_bufs = fn.output_buffers();
    if (!b.complete() && !out_bufs.empty() && d < out_bufs[0].dimensions()) {
        const Parameter &ob = out_bufs[0];
        if (!b.min) {
            b.min = try_eval_estimated_i64(ob.min_constraint_estimate(d), param_scope, false, &estimate_subs);
        }
        if (!b.extent) {
            if (auto ee = try_eval_estimated_i64(ob.extent_constraint_estimate(d), param_scope, true, &estimate_subs)) {
                b.extent = std::max<int64_t>(1, *ee);
            }
        }
    }
}

// The constant region consumers require (merged with constant update-stage writes when an update
// does not keep dim `d` pure), when it is finite and sane.
void bound_from_const_required_box(const Function &fn,
                                   int d,
                                   const Box &const_req_box,
                                   const Box &const_update_box,
                                   PartialDimBound &b) {
    if (static_cast<size_t>(d) >= const_req_box.size()) {
        return;
    }
    auto cmin = try_eval_const_i64(const_req_box[d].min);
    auto cmax = try_eval_const_i64(const_req_box[d].max);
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
        if (!b.min) {
            b.min = *cmin;
            b.min_is_const = true;
        }
        if (!b.extent) {
            b.extent = *cmax - *cmin + 1;
            b.extent_is_const = true;
        }
    }
}

// A symbolic interval (propagated requirement or update write), when it evaluates to a sane range.
void bound_from_interval(const Interval &iv,
                         const Scope<Interval> &param_scope,
                         const std::map<std::string, Expr> &estimate_subs,
                         PartialDimBound &b) {
    auto bmin = try_eval_estimated_i64(iv.min, param_scope, false, &estimate_subs);
    auto bmax = try_eval_estimated_i64(iv.max, param_scope, true, &estimate_subs);
    if (bmin && bmax && *bmax >= *bmin && (*bmax - *bmin + 1) <= kMaxSaneDimExtent) {
        if (!b.min) {
            b.min = *bmin;
        }
        if (!b.extent) {
            b.extent = *bmax - *bmin + 1;
        }
    }
}

// Resolves `DimBound` for dimension `d` of `fn` by cascading explicit `Func::bound()`, output
// buffer constraints, `set_estimate()`, constant consumer requirements, downstream
// `boxes_required`, and update `boxes_provided`, falling back to a name-based default extent.
DimBound resolve_func_dim_bound(const Function &fn,
                                bool is_output,
                                int d,
                                int dims,
                                const FuncGraphConfig &dtune,
                                const Scope<Interval> &param_scope,
                                const std::map<std::string, Expr> &estimate_subs,
                                const Box *propagated_req_box,
                                const Box &update_provided_box,
                                const Box *const_req_box,
                                const Box &const_update_box) {
    const std::string &var = fn.args()[d];
    PartialDimBound b;
    bound_from_schedule(fn, var, param_scope, estimate_subs, b);
    bound_from_output_buffer(fn, d, param_scope, estimate_subs, b);
    if (!b.complete()) {
        bound_from_estimates(fn, var, d, param_scope, estimate_subs, b);
    }
    if (!is_output && !b.complete() && const_req_box != nullptr) {
        bound_from_const_required_box(fn, d, *const_req_box, const_update_box, b);
    }
    if (!b.complete() && propagated_req_box != nullptr && static_cast<size_t>(d) < propagated_req_box->size()) {
        bound_from_interval((*propagated_req_box)[d], param_scope, estimate_subs, b);
    }
    if (!b.complete() && static_cast<size_t>(d) < update_provided_box.size()) {
        bound_from_interval(update_provided_box[d], param_scope, estimate_subs, b);
    }

    DimBound db;
    db.var = var;
    db.min_est = b.min.value_or(0);
    db.extent_est = std::clamp<int64_t>(
        b.extent.value_or(default_extent_for_dim(var, d, dims, dtune)),
        1, kMaxSaneDimExtent);
    db.is_constant = (b.min_is_const && b.extent_is_const);
    db.is_rvar = false;
    return db;
}

// Propagates `root_bounds` and `estimated_root_bytes` backward from outputs to producers.
void propagate_root_bounds_backward(const std::vector<std::string> &order,
                                    const FuncGraphConfig &dtune,
                                    const Scope<Interval> &param_scope,
                                    const FuncValueBounds &const_func_val_bounds,
                                    const FuncValueBounds &est_func_val_bounds,
                                    FuncGraphInfo &dag) {
    const int num_nodes = static_cast<int>(dag.nodes.size());
    const std::map<std::string, Expr> &estimate_subs = dag.estimate_substitutions;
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
                ActiveEstimateSubs upd_subs = make_active_estimate_subs(estimate_subs, fn.args(), &upd);
                Scope<Interval> upd_scope;
                Scope<Interval> const_upd_scope;
                upd_scope.set_containing_scope(&param_scope);
                for (const ReductionVariable &rv : upd.schedule().rvars()) {
                    int64_t rmin = try_eval_estimated_i64(rv.min, param_scope, false, &upd_subs.get()).value_or(0);
                    int64_t rext = std::max<int64_t>(
                        1, try_eval_estimated_i64(rv.extent, param_scope, true, &upd_subs.get())
                               .value_or(dtune.default_high_dim_extent));
                    push_dim_interval(upd_scope, rv.var, rmin, rext);
                    auto crmin = try_eval_const_i64(rv.min);
                    auto crext = try_eval_const_i64(rv.extent);
                    if (crmin && crext && *crext >= 1) {
                        push_dim_interval(const_upd_scope, rv.var, *crmin, *crext);
                    }
                }
                Box b(upd.args().size());
                Box cb(upd.args().size());
                for (size_t d = 0; d < upd.args().size(); ++d) {
                    Expr lhs_est = upd_subs.apply_and_simplify(upd.args()[d]);
                    b[d] = bounds_of_expr_in_scope(lhs_est, upd_scope, est_func_val_bounds);
                    cb[d] = bounds_of_expr_in_scope(upd.args()[d], const_upd_scope, const_func_val_bounds);
                }
                merge_boxes(update_provided_box, b);
                merge_boxes(const_update_box, cb);
            }
        }

        ActiveEstimateSubs pure_subs = make_active_estimate_subs(estimate_subs, fn.args(), nullptr);
        int64_t pts = 1;
        for (int d = 0; d < dims; ++d) {
            node.root_bounds[d] = resolve_func_dim_bound(
                fn, node.is_output, d, dims, dtune, param_scope, pure_subs.get(),
                req_box_ptr, update_provided_box, creq_box_ptr, const_update_box);
            pts = saturating_mul_i64_half_max(pts, std::max<int64_t>(1, node.root_bounds[d].extent_est));
        }
        node.estimated_root_points = std::max<int64_t>(1, pts);
        node.estimated_root_bytes = std::max<int64_t>(
            node.bytes_per_point, saturating_mul_i64_half_max(node.estimated_root_points, node.bytes_per_point));

        Scope<Interval> pure_scope;
        Scope<Interval> const_pure_scope;
        pure_scope.set_containing_scope(&param_scope);
        for (const DimBound &db : node.root_bounds) {
            push_dim_interval(pure_scope, db.var, db.min_est, db.extent_est);
            if (db.is_constant) {
                push_dim_interval(const_pure_scope, db.var, db.min_est, db.extent_est);
            }
        }

        if (node.is_extern) {
            if (fn.extern_definition_proxy_expr().defined()) {
                Expr proxy_est = pure_subs.apply_and_simplify(fn.extern_definition_proxy_expr());
                merge_box_map(required_boxes,
                              boxes_required(proxy_est, pure_scope, est_func_val_bounds));
            }
            for (const ExternFuncArgument &ext_arg : fn.extern_arguments()) {
                if (ext_arg.is_expr() && ext_arg.expr.defined()) {
                    Expr arg_est = pure_subs.apply_and_simplify(ext_arg.expr);
                    merge_box_map(required_boxes, boxes_required(arg_est, pure_scope, est_func_val_bounds));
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
            ActiveEstimateSubs st_subs = make_active_estimate_subs(estimate_subs, fn.args(), &def);
            Scope<Interval> stage_scope;
            Scope<Interval> const_stage_scope;
            stage_scope.set_containing_scope(&pure_scope);
            const_stage_scope.set_containing_scope(&const_pure_scope);
            for (const ReductionVariable &rv : def.schedule().rvars()) {
                int64_t rmin = try_eval_estimated_i64(rv.min, stage_scope, false, &st_subs.get()).value_or(0);
                int64_t rext = std::max<int64_t>(
                    1, try_eval_estimated_i64(rv.extent, stage_scope, true, &st_subs.get()).value_or(kDefaultRVarExtent));
                push_dim_interval(stage_scope, rv.var, rmin, rext);
                auto crmin = try_eval_const_i64(rv.min);
                auto crext = try_eval_const_i64(rv.extent);
                if (crmin && crext && *crext >= 1) {
                    push_dim_interval(const_stage_scope, rv.var, *crmin, *crext);
                }
            }
            for (const Expr &v : def.values()) {
                if (v.defined()) {
                    merge_box_map(required_boxes,
                                  boxes_required(st_subs.apply_and_simplify(v), stage_scope, est_func_val_bounds));
                    merge_box_map(const_required_boxes, boxes_required(v, const_stage_scope, const_func_val_bounds));
                }
            }
            for (const Expr &a : def.args()) {
                if (a.defined()) {
                    merge_box_map(required_boxes,
                                  boxes_required(st_subs.apply_and_simplify(a), stage_scope, est_func_val_bounds));
                    merge_box_map(const_required_boxes, boxes_required(a, const_stage_scope, const_func_val_bounds));
                }
            }
            if (def.predicate().defined()) {
                merge_box_map(required_boxes,
                              boxes_required(st_subs.apply_and_simplify(def.predicate()), stage_scope, est_func_val_bounds));
                merge_box_map(const_required_boxes, boxes_required(def.predicate(), const_stage_scope, const_func_val_bounds));
            }
        };

        propagate_def_boxes(fn.definition());
        for (const Definition &upd : fn.updates()) {
            propagate_def_boxes(upd);
        }
    }
}

// Edge geometry per consumer axis (x = first pure arg, y = second), used to step pyramid octaves.
struct EdgeAxisFlags {
    bool decimates_x = false;
    bool decimates_y = false;
    bool upsamples_x = false;
    bool upsamples_y = false;
};

// Populates `StageAnalysis` and incoming `EdgeFootprint`s for an extern `FuncNode`.
void analyze_extern_func_node(int node_idx,
                              const std::unordered_map<std::string, int> &lookup_index,
                              FuncGraphInfo &dag,
                              std::vector<EdgeAxisFlags> &edge_axes) {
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
        ef.producer_idx = static_cast<FuncId>(pit->second);
        ef.consumer_idx = static_cast<FuncId>(node_idx);
        ef.producer_name = prod_node.name;
        ef.consumer_name = node.name;
        ef.consumer_stage = 0;
        ef.is_pointwise = false;
        ef.stencil_span_per_dim.assign(prod_fn.dimensions(), 1);
        node.incoming_edges.push_back(std::move(ef));
        edge_axes.push_back(EdgeAxisFlags{});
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

// True when an update stage's `RDom::where` predicate, `Select` conditions, or `mux` selectors
// depend on RVars but not on the stride-1 pure var `stride1_var`. Moving the stride-1 loop inside
// the RVar loops then hoists that control out of the inner SIMD loop while keeping the
// per-point RVar order.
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

// True when a pure definition evaluates coordinate-dependent `Select`, `Min`, or `Max` (as
// `BoundaryConditions` wrappers do). Inlining such a producer into a K-tap stencil repeats the
// clamp K times per point; staging it via `.in()` or a tile buffer evaluates it once.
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

// Accumulates, per pure dim `d`, the LCM of the moduli `m` (2 <= m <= `max_phase_period`) of
// `Mod(e, m)`, `Div(e, m)`, and `shift_right(e, k)` where `e` depends only on `f_args[d]`, and the
// narrowest loaded/stored element width. Aligning splits/unrolls to the phase period lets
// `Simplify` fold interleaved (e.g. Bayer) phase selects; the element width sizes narrow SIMD loads.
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

// For associative update stages, counts per pure axis how many RVar-indexed operands are
// unit-stride along it (coalesced) and how many do not depend on it (broadcast). Sets
// `sa.reuse_lane_dim` to the best axis that both coalesces and broadcasts at least one operand
// (e.g. the output-channel axis of a convolution), and ranks the other broadcast axes as
// `broadcast_partner_dims` for outer-product register blocking.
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
        if (sa.pure_dims[static_cast<size_t>(d)].extent_est < kMinReuseLaneExtent) {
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
                push_rvar_scope(scope, node.stages[s].rvars);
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
            node.cut_reason = CutReason::IsolatedSink;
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
                node.cut_reason = CutReason::SharedAcrossSubgraphs;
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

// Inputs shared by every stage of `analyze_program_graph`.
struct GraphAnalysisInputs {
    const Scope<Interval> &param_scope;
    const FuncValueBounds &func_val_bounds;
    const std::map<std::string, Expr> &estimate_subs;
    const FuncGraphConfig &dtune;
    const std::unordered_map<std::string, int> &lookup_index;
};

// Sets `uses_fp64` and `uses_int64` from `node.output_types` and non-handle value expressions
// in `node.func`'s pure and update definitions.
void detect_64bit_types_in_func_node(FuncNode &node) {
    auto record_type = [&](Type raw_t) {
        const Type t = raw_t.element_of();
        if (t.is_handle() || t.bits() != 64) {
            return;
        }
        if (t.is_float()) {
            node.uses_fp64 = true;
        } else if (t.is_int() || t.is_uint()) {
            node.uses_int64 = true;
        }
    };
    for (const Type &t : node.output_types) {
        record_type(t);
    }
    if (node.is_extern || !node.func.get_contents().defined()) {
        return;
    }
    std::unordered_set<const IRNode *> visited;
    auto scan_expr = [&](const Expr &root) {
        if (!root.defined() || (node.uses_fp64 && node.uses_int64)) {
            return;
        }
        visit_with(
            root,
            [&](auto *self, const Let *op) {
                if (!visited.insert(op).second) {
                    return;
                }
                if (op->value.defined() && !op->value.type().is_handle()) {
                    op->value.accept(self);
                }
                if (op->body.defined() && !op->type.is_handle()) {
                    record_type(op->type);
                    op->body.accept(self);
                }
            },
            [&](auto *self, const Cast *op) {
                if (!visited.insert(op).second || op->type.is_handle()) {
                    return;
                }
                record_type(op->type);
                if (op->value.defined() && !op->value.type().is_handle()) {
                    op->value.accept(self);
                }
            },
            [&](auto *, const Load *op) {
                if (!visited.insert(op).second || op->type.is_handle()) {
                    return;
                }
                record_type(op->type);
            },
            [&](auto *self, const Call *op) {
                if (!visited.insert(op).second || op->type.is_handle()) {
                    return;
                }
                record_type(op->type);
                for (const Expr &a : op->args) {
                    if (a.defined() && !a.type().is_handle()) {
                        a.accept(self);
                    }
                }
            },
            [&](auto *self, const auto *op) {
                if (!visited.insert(op).second) {
                    return;
                }
                using NodeT = std::decay_t<decltype(*op)>;
                if constexpr (std::is_base_of_v<BaseExprNode, NodeT>) {
                    if (op->type.is_handle()) {
                        return;
                    }
                    record_type(op->type);
                }
                self->visit_base(op);
            });
    };
    const Function &fn = node.func;
    if (fn.has_pure_definition()) {
        for (const Expr &v : fn.definition().values()) {
            scan_expr(v);
        }
    }
    for (const Definition &upd : fn.updates()) {
        for (const Expr &v : upd.values()) {
            scan_expr(v);
        }
    }
}

// Sets `has_interleaved_output_stride` when the output buffer gives a later dim stride 1.
void detect_output_layout(FuncNode &node) {
    const Function &fn = node.func;
    if (fn.output_buffers().empty() || fn.output_buffers()[0].dimensions() < 2) {
        return;
    }
    const Parameter &ob = fn.output_buffers()[0];
    std::optional<int64_t> s0 = try_eval_const_i64(ob.stride_constraint(0));
    for (int od = 1; od < ob.dimensions(); ++od) {
        std::optional<int64_t> sd = try_eval_const_i64(ob.stride_constraint(od));
        if (sd && *sd == 1 && (!s0 || *s0 > 1)) {
            node.has_interleaved_output_stride = true;
            break;
        }
    }
}

// Unsplit pure dims of a stage, read directly from `fn.args()` / `def.args()` (matching
// Function.cpp) so pre-existing splits/reorders on partially-scheduled pipelines never pollute
// StageAnalysis. Dims without a root bound get a default `DimBound`.
std::vector<DimBound> build_stage_pure_dims(const std::vector<std::string> &f_args,
                                            const Definition &def,
                                            bool is_pure,
                                            const std::unordered_map<std::string, DimBound> &pure_bound_by_name) {
    auto bound_for = [&](const std::string &name) {
        auto pb_it = pure_bound_by_name.find(name);
        if (pb_it != pure_bound_by_name.end()) {
            return pb_it->second;
        }
        DimBound db;
        db.var = name;
        return db;
    };
    std::vector<DimBound> dims;
    if (is_pure) {
        for (const std::string &arg_name : f_args) {
            dims.push_back(bound_for(arg_name));
        }
    } else {
        const auto &upd_args = def.args();
        for (size_t ai = 0; ai < upd_args.size() && ai < f_args.size(); ++ai) {
            const Variable *v = upd_args[ai].as<Variable>();
            if (v && !v->param.defined() && !v->reduction_domain.defined() && v->name == f_args[ai]) {
                dims.push_back(bound_for(v->name));
            }
        }
    }
    return dims;
}

// RVar bounds of a stage, estimated with the Func's root bounds in scope.
std::vector<DimBound> build_stage_rvars(const Definition &def,
                                        const std::vector<std::string> &f_args,
                                        const std::vector<DimBound> &root_bounds,
                                        const Scope<Interval> &param_scope,
                                        const std::map<std::string, Expr> &estimate_subs) {
    ActiveEstimateSubs st_subs = make_active_estimate_subs(estimate_subs, f_args, &def);
    Scope<Interval> stage_scope;
    stage_scope.set_containing_scope(&param_scope);
    for (const DimBound &db : root_bounds) {
        push_dim_interval(stage_scope, db.var, db.min_est, db.extent_est);
    }
    std::vector<DimBound> rvars;
    for (const ReductionVariable &rv : def.schedule().rvars()) {
        auto cmin = try_eval_const_i64(rv.min);
        auto cext = try_eval_const_i64(rv.extent);
        int64_t rmin = cmin ? *cmin : try_eval_estimated_i64(rv.min, stage_scope, false, &st_subs.get()).value_or(0);
        int64_t rext = cext ? *cext : try_eval_estimated_i64(rv.extent, stage_scope, true, &st_subs.get()).value_or(kDefaultRVarExtent);
        rext = std::clamp<int64_t>(rext, 1, kMaxSaneDimExtent);

        DimBound rdb;
        rdb.var = rv.var;
        rdb.min_est = rmin;
        rdb.extent_est = rext;
        rdb.is_constant = (cmin.has_value() && cext.has_value());
        rdb.is_rvar = true;
        rvars.push_back(rdb);
        push_dim_interval(stage_scope, rv.var, rmin, rext);
    }
    return rvars;
}

// Halide Func and Image calls in a stage's values, LHS args, and predicate.
std::vector<CollectedCallSite> collect_definition_calls(const Definition &def, int max_let_nodes) {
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
    return call_sites;
}

// IR live-range vector count: outputs + distinct load sites + distinct Let bindings (capped).
int estimate_live_ssa_values(const Definition &def,
                             const std::vector<CollectedCallSite> &call_sites,
                             size_t num_visited_lets) {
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
                         static_cast<int>(std::min<size_t>(num_visited_lets / 2, 4));
    return std::clamp(live_est, 2, 14);
}

// Required boxes of a stage at interior probe points: the domain midpoint, the midpoint shifted by
// `kShiftProbeOffset` along x / y, and narrow / wide windows along x / y (the finite-difference
// sublinear probe, which catches real-valued resampling such as `cast<int>(floor(x / scale))`).
struct ProbeBoxes {
    bool can_probe_x = false;
    bool can_probe_y = false;
    bool can_probe_win_x = false;
    bool can_probe_win_y = false;
    std::map<std::string, Box> base;
    std::map<std::string, Box> shift_x;
    std::map<std::string, Box> shift_y;
    std::map<std::string, Box> narrow_x;
    std::map<std::string, Box> wide_x;
    std::map<std::string, Box> narrow_y;
    std::map<std::string, Box> wide_y;
};

ProbeBoxes compute_probe_boxes(const Definition &def,
                               const std::vector<std::string> &f_args,
                               const std::vector<DimBound> &root_bounds,
                               const std::vector<DimBound> &rvars,
                               const GraphAnalysisInputs &in) {
    ActiveEstimateSubs st_subs = make_active_estimate_subs(in.estimate_subs, f_args, &def);
    std::vector<Expr> est_values;
    est_values.reserve(def.values().size());
    for (const Expr &v : def.values()) {
        est_values.push_back(st_subs.apply_and_simplify(v));
    }
    std::vector<Expr> est_args;
    est_args.reserve(def.args().size());
    for (const Expr &a : def.args()) {
        est_args.push_back(st_subs.apply_and_simplify(a));
    }

    auto make_point_scope = [&](int shift_dim, int64_t shift_amount) {
        Scope<Interval> pt_scope;
        pt_scope.set_containing_scope(&in.param_scope);
        for (size_t d = 0; d < root_bounds.size(); ++d) {
            const DimBound &db = root_bounds[d];
            int64_t mid = db.min_est + std::max<int64_t>(0, db.extent_est / 2);
            if (static_cast<int>(d) == shift_dim) {
                mid += shift_amount;
            }
            Expr pe = clamp_i32_expr(mid);
            pt_scope.push(db.var, Interval(pe, pe));
        }
        push_rvar_scope(pt_scope, rvars);
        return pt_scope;
    };

    auto make_window_scope = [&](int win_dim, int64_t win_ext) {
        Scope<Interval> w_scope;
        w_scope.set_containing_scope(&in.param_scope);
        for (size_t d = 0; d < root_bounds.size(); ++d) {
            const DimBound &db = root_bounds[d];
            int64_t lo = db.min_est + std::max<int64_t>(0, (db.extent_est - win_ext) / 2);
            int64_t hi = (static_cast<int>(d) == win_dim) ? (lo + win_ext - 1) : lo;
            w_scope.push(db.var, Interval(clamp_i32_expr(lo), clamp_i32_expr(hi)));
        }
        push_rvar_scope(w_scope, rvars);
        return w_scope;
    };

    auto boxes_at = [&](const Scope<Interval> &pt_scope) {
        std::map<std::string, Box> res;
        for (const Expr &v : est_values) {
            if (v.defined()) {
                merge_box_map(res, boxes_required(v, pt_scope, in.func_val_bounds));
            }
        }
        for (const Expr &a : est_args) {
            if (a.defined()) {
                merge_box_map(res, boxes_required(a, pt_scope, in.func_val_bounds));
            }
        }
        return res;
    };

    ProbeBoxes p;
    p.base = boxes_at(make_point_scope(-1, 0));
    p.can_probe_x = (root_bounds.size() >= 1 && root_bounds[0].extent_est >= kMinShiftProbeExtent);
    p.can_probe_y = (root_bounds.size() >= 2 && root_bounds[1].extent_est >= kMinShiftProbeExtent);
    if (p.can_probe_x) {
        p.shift_x = boxes_at(make_point_scope(0, kShiftProbeOffset));
    }
    if (p.can_probe_y) {
        p.shift_y = boxes_at(make_point_scope(1, kShiftProbeOffset));
    }
    p.can_probe_win_x = (root_bounds.size() >= 1 && root_bounds[0].extent_est >= kMinWindowProbeExtent);
    p.can_probe_win_y = (root_bounds.size() >= 2 && root_bounds[1].extent_est >= kMinWindowProbeExtent);
    if (p.can_probe_win_x) {
        p.narrow_x = boxes_at(make_window_scope(0, kNarrowProbeWindow));
        p.wide_x = boxes_at(make_window_scope(0, kWideProbeWindow));
    }
    if (p.can_probe_win_y) {
        p.narrow_y = boxes_at(make_window_scope(1, kNarrowProbeWindow));
        p.wide_y = boxes_at(make_window_scope(1, kWideProbeWindow));
    }
    return p;
}

// Call sites of one stage grouped by target (Halide Funcs and Image inputs; self-calls skipped).
struct TargetCallGroup {
    std::string name;
    Call::CallType call_type = Call::Halide;
    int prod_idx = -1;
    std::vector<const CollectedCallSite *> sites;
};

std::vector<TargetCallGroup> group_call_sites_by_target(const std::vector<CollectedCallSite> &call_sites,
                                                        int node_idx,
                                                        const std::unordered_map<std::string, int> &lookup_index,
                                                        const FuncGraphInfo &dag) {
    std::vector<TargetCallGroup> groups;
    std::map<std::string, size_t> group_map;
    for (const CollectedCallSite &cs : call_sites) {
        int prod_idx = -1;
        if (cs.call_type == Call::Halide) {
            auto pit = lookup_index.find(cs.target_name);
            if (pit == lookup_index.end() || pit->second == node_idx) {
                continue;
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
    return groups;
}

// Stride-1 votes per pure dim, seeded by the LHS var stored to the output buffer's stride-1 dim.
std::vector<int> seed_stride1_votes(const Function &fn, const Definition &def, const StageAnalysis &sa) {
    std::vector<int> stride1_votes(sa.pure_dims.size(), 0);
    if (sa.pure_dims.empty() || def.args().empty()) {
        return stride1_votes;
    }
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
    return stride1_votes;
}

// Per-stage inputs for analyzing the edges into one stage.
struct StageEdgeInputs {
    const GraphAnalysisInputs &in;
    const std::vector<std::string> &f_args;
    const std::set<std::string> &pure_var_set;
    const std::set<std::string> &rvar_set;
    const ProbeBoxes &probes;
    int max_let_nodes = 1;
};

// Root extent of producer dim `pd`, or `fallback` for Image inputs and out-of-range dims.
int64_t producer_extent(const FuncGraphInfo &dag, const TargetCallGroup &grp, int pd, int64_t fallback) {
    return (grp.prod_idx >= 0 && pd < static_cast<int>(dag.nodes[grp.prod_idx].root_bounds.size())) ?
               dag.nodes[grp.prod_idx].root_bounds[pd].extent_est :
               fallback;
}

AccessRelation edge_access_relation(const FuncGraphInfo &dag,
                                    const StageEdgeInputs &se,
                                    const TargetCallGroup &grp,
                                    const StageAnalysis &sa) {
    const int max_let_nodes = se.max_let_nodes;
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
    AccessRelation rel =
        analyze_multi_site_access(stage_pure_names, stage_rvar_names, site_arg_lists, prod_exts, max_let_nodes);

    // Refine `UnboundedGather` -> `BoundedGather` using `estimate_subs` (e.g. `clamp(..., -rad, rad)`
    // or `x + sample_locations(x, y, s)[0]` where `rad` depends on estimated scalar Params), without
    // altering non-gather dimensions or marking symbolic bounds as compile-time constants.
    bool has_unbounded_gather = false;
    for (const DimRelation &dr : rel.dims) {
        if (dr.kind == CoordKind::UnboundedGather) {
            has_unbounded_gather = true;
            break;
        }
    }
    if (!has_unbounded_gather || (se.in.estimate_subs.empty() && se.in.func_val_bounds.empty())) {
        return rel;
    }

    std::vector<std::string> all_loop_vars = se.f_args;
    all_loop_vars.insert(all_loop_vars.end(), stage_rvar_names.begin(), stage_rvar_names.end());
    ActiveEstimateSubs st_subs = make_active_estimate_subs(se.in.estimate_subs, all_loop_vars, nullptr);

    std::vector<std::vector<Expr>> est_site_args = site_arg_lists;
    if (!st_subs.empty()) {
        for (std::vector<Expr> &args : est_site_args) {
            for (Expr &a : args) {
                a = st_subs.apply_and_simplify(a);
            }
        }
    }
    AccessRelation est_rel =
        analyze_multi_site_access(stage_pure_names, stage_rvar_names, est_site_args, prod_exts, max_let_nodes);

    for (size_t d = 0; d < rel.dims.size(); ++d) {
        if (rel.dims[d].kind != CoordKind::UnboundedGather) {
            continue;
        }
        if (d < est_rel.dims.size() && est_rel.dims[d].kind == CoordKind::BoundedGather) {
            rel.dims[d].kind = CoordKind::BoundedGather;
            rel.dims[d].min_offset = est_rel.dims[d].min_offset;
            rel.dims[d].max_offset = est_rel.dims[d].max_offset;
            continue;
        }

        const int64_t p_ext = (d < prod_exts.size()) ? prod_exts[d] : 0;
        auto try_bound_delta = [&](const std::string &base_var, int64_t &out_lo, int64_t &out_hi) -> bool {
            int64_t min_lo = std::numeric_limits<int64_t>::max();
            int64_t max_hi = std::numeric_limits<int64_t>::min();
            bool any_site = false;
            for (const std::vector<Expr> &args : est_site_args) {
                if (d >= args.size() || !args[d].defined()) {
                    return false;
                }
                Expr delta = args[d];
                if (!base_var.empty()) {
                    Type dt = delta.type().element_of();
                    if (!dt.is_int() && !dt.is_uint()) {
                        return false;
                    }
                    delta = simplify(delta - Variable::make(dt, base_var));
                }
                Interval iv = bounds_of_expr_in_scope(
                    delta, Scope<Interval>::empty_scope(), se.in.func_val_bounds);
                auto lo = iv.has_lower_bound() ? try_eval_const_i64(iv.min) : std::nullopt;
                auto hi = iv.has_upper_bound() ? try_eval_const_i64(iv.max) : std::nullopt;
                if (!lo || !hi || *hi < *lo || *lo < -kMaxScopeI32 || *hi > kMaxScopeI32) {
                    return false;
                }
                min_lo = (std::min)(min_lo, *lo);
                max_hi = (std::max)(max_hi, *hi);
                any_site = true;
            }
            if (!any_site || max_hi < min_lo) {
                return false;
            }
            const int64_t span = max_hi - min_lo + 1;
            if (p_ext > 0 && span >= p_ext) {
                return false;
            }
            out_lo = min_lo;
            out_hi = max_hi;
            return true;
        };

        int64_t lo = 0, hi = 0;
        bool bounded = try_bound_delta("", lo, hi);
        if (!bounded && d < stage_pure_names.size()) {
            bounded = try_bound_delta(stage_pure_names[d], lo, hi);
        }
        for (size_t pv_i = 0; !bounded && pv_i < stage_pure_names.size(); ++pv_i) {
            if (pv_i != d) {
                bounded = try_bound_delta(stage_pure_names[pv_i], lo, hi);
            }
        }
        if (bounded) {
            rel.dims[d].kind = CoordKind::BoundedGather;
            rel.dims[d].min_offset = lo;
            rel.dims[d].max_offset = hi;
        }
    }
    return rel;
}

// Syntactic offset/scale analysis across call sites: stencil spans, integer up/downsampling,
// stride-1 votes and transposed access on the producer's contiguous axis.
void apply_syntactic_coords(const StageEdgeInputs &se,
                            const TargetCallGroup &grp,
                            int pdims,
                            FuncNode &node,
                            StageAnalysis &sa,
                            std::vector<int> &stride1_votes,
                            EdgeFootprint &ef,
                            EdgeAxisFlags &axes) {
    const std::vector<std::string> &f_args = se.f_args;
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
            LinearCoordPattern pat = match_linear_coord(cs->unfolded_args[pd], se.pure_var_set);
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
                    axes.decimates_x = true;
                } else if (f_args.size() >= 2 && pat.pure_var == f_args[1]) {
                    axes.decimates_y = true;
                }
            }
            if (pat.div_factor >= 2) {
                ef.is_upsample = true;
                ef.decimation_factor = std::max(ef.decimation_factor, pat.div_factor);
                ef.scale_den = std::max(ef.scale_den, pat.div_factor);
                if (!f_args.empty() && pat.pure_var == f_args[0]) {
                    axes.upsamples_x = true;
                    if (pat.div_factor <= kMaxAlignQuantum) {
                        node.align_quantum_x = std::min(kMaxAlignQuantum, std::lcm(node.align_quantum_x, pat.div_factor));
                    }
                } else if (f_args.size() >= 2 && pat.pure_var == f_args[1]) {
                    axes.upsamples_y = true;
                    if (pat.div_factor <= kMaxAlignQuantum) {
                        node.align_quantum_y = std::min(kMaxAlignQuantum, std::lcm(node.align_quantum_y, pat.div_factor));
                    }
                }
            }
            // Stride-1 and transpose discovery on the producer's contiguous axis (pd == 0).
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
            if (span >= 1 && span <= kMaxStencilSpan) {
                ef.stencil_span_per_dim[pd] = std::max(ef.stencil_span_per_dim[pd], span);
            }
        }
    }

    // A 3D+ producer read with 1:1 affine spatial `(x, y)` coordinates that only selects
    // data-dependently along a level/channel axis `d >= 2` (e.g. a pyramid level lookup) keeps
    // `(x, y)` strip/tile bounds local, so it is not a full-volume gather.
    if (ef.has_data_dependent_gather && pdims >= 3 && affine_spatial_dims >= 2 &&
        !ef.is_upsample && !ef.is_downsample) {
        ef.has_data_dependent_gather = false;
    }
}

// Interior-point `boxes_required` spans, and up/downsampling detected from how far the required
// box moves when the consumer point shifts by `kShiftProbeOffset`.
void apply_shift_probe(const StageEdgeInputs &se,
                       const FuncGraphInfo &dag,
                       const TargetCallGroup &grp,
                       int pdims,
                       EdgeFootprint &ef,
                       EdgeAxisFlags &axes) {
    const ProbeBoxes &probes = se.probes;
    const Scope<Interval> &param_scope = se.in.param_scope;
    const std::map<std::string, Expr> &estimate_subs = se.in.estimate_subs;
    auto b_it = probes.base.find(grp.name);
    if (b_it == probes.base.end()) {
        return;
    }
    const Box &b0 = b_it->second;
    int bounded_shifting_spatial_dims = 0;
    for (int pd = 0; pd < pdims && static_cast<size_t>(pd) < b0.size(); ++pd) {
        auto mn0 = try_eval_estimated_i64(b0[pd].min, param_scope, false, &estimate_subs);
        auto mx0 = try_eval_estimated_i64(b0[pd].max, param_scope, true, &estimate_subs);
        if (!mn0 || !mx0 || *mx0 < *mn0) {
            continue;
        }
        int64_t span = *mx0 - *mn0 + 1;
        int64_t prod_ext = producer_extent(dag, grp, pd, kUnknownProducerExtent);
        bool shifts_locally = false;
        auto check_shift = [&](const std::map<std::string, Box> &sboxes, bool &dec_flag, bool &up_flag) {
            auto sit = sboxes.find(grp.name);
            if (sit == sboxes.end() || static_cast<size_t>(pd) >= sit->second.size()) {
                return;
            }
            auto mns = try_eval_estimated_i64(sit->second[pd].min, param_scope, false, &estimate_subs);
            if (!mns) {
                return;
            }
            int64_t delta = std::abs(*mns - *mn0);
            if (delta > 0) {
                shifts_locally = true;
            }
            // A producer box that moves `k * offset` decimates by `k`; one that moves `offset / k`
            // upsamples by `k`.
            if (delta >= 2 * kShiftProbeOffset && delta <= 64 * kShiftProbeOffset && (delta % kShiftProbeOffset) == 0) {
                ef.is_downsample = true;
                ef.decimation_factor = std::max(ef.decimation_factor, static_cast<int>(delta / kShiftProbeOffset));
                dec_flag = true;
            } else if (delta >= 1 && delta <= kShiftProbeOffset / 2 && (kShiftProbeOffset % delta) == 0) {
                ef.is_upsample = true;
                ef.decimation_factor = std::max(ef.decimation_factor, static_cast<int>(kShiftProbeOffset / delta));
                up_flag = true;
            }
        };
        if (probes.can_probe_x) {
            check_shift(probes.shift_x, axes.decimates_x, axes.upsamples_x);
        }
        if (probes.can_probe_y) {
            check_shift(probes.shift_y, axes.decimates_y, axes.upsamples_y);
        }
        if (pd < 2 && shifts_locally && span >= 1 && span <= 256 && span * 2 <= prod_ext) {
            ++bounded_shifting_spatial_dims;
            ef.stencil_span_per_dim[pd] = std::max(ef.stencil_span_per_dim[pd], span);
        } else if (span >= 1 && span <= kMaxStencilSpan && !ef.has_data_dependent_gather) {
            ef.stencil_span_per_dim[pd] = std::max(ef.stencil_span_per_dim[pd], span);
        }
    }
    if (ef.has_data_dependent_gather && pdims >= 3 && bounded_shifting_spatial_dims >= 2 &&
        !ef.is_upsample && !ef.is_downsample) {
        ef.has_data_dependent_gather = false;
    }
}

// Peels pure-variable-invariant outer `Min`/`Max` clamps and `likely` tags so unit-stride
// boundary wrappers (`BoundaryConditions::repeat_edge`) are never mistaken for sublinear upsamples.
Expr peel_pure_invariant_clamps(Expr e, const std::set<std::string> &pure_var_set) {
    while (e.defined()) {
        if (const Call *c = e.as<Call>()) {
            if ((c->is_intrinsic(Call::likely) || c->is_intrinsic(Call::likely_if_innermost)) &&
                c->args.size() == 1) {
                e = c->args[0];
                continue;
            }
        }
        if (const Min *mn = e.as<Min>()) {
            if (!expr_uses_any_var(mn->b, pure_var_set)) {
                e = mn->a;
                continue;
            }
            if (!expr_uses_any_var(mn->a, pure_var_set)) {
                e = mn->b;
                continue;
            }
        }
        if (const Max *mx = e.as<Max>()) {
            if (!expr_uses_any_var(mx->b, pure_var_set)) {
                e = mx->a;
                continue;
            }
            if (!expr_uses_any_var(mx->a, pure_var_set)) {
                e = mx->b;
                continue;
            }
        }
        break;
    }
    return e;
}

// Finite-difference sublinear test: if the required producer span barely grows between the
// narrow and wide consumer windows, the edge is an upsample by roughly the extent ratio.
void apply_sublinear_probe(const StageEdgeInputs &se,
                           const FuncGraphInfo &dag,
                           const FuncNode &node,
                           const TargetCallGroup &grp,
                           int pdims,
                           EdgeFootprint &ef,
                           EdgeAxisFlags &axes) {
    if (ef.has_data_dependent_gather || ef.is_downsample || ef.is_upsample) {
        return;
    }
    const Scope<Interval> &param_scope = se.in.param_scope;
    const std::map<std::string, Expr> &estimate_subs = se.in.estimate_subs;
    auto probe_sublinear_dim = [&](int cons_dim,
                                   const std::map<std::string, Box> &narrow_map,
                                   const std::map<std::string, Box> &wide_map,
                                   bool &up_flag) {
        if (cons_dim < 0 || static_cast<size_t>(cons_dim) >= se.f_args.size() ||
            static_cast<size_t>(cons_dim) >= node.root_bounds.size()) {
            return;
        }
        auto it_n = narrow_map.find(grp.name);
        auto it_w = wide_map.find(grp.name);
        if (it_n == narrow_map.end() || it_w == wide_map.end()) {
            return;
        }
        const std::set<std::string> cvar_set{se.f_args[static_cast<size_t>(cons_dim)]};
        const int64_t cons_ext = node.root_bounds[static_cast<size_t>(cons_dim)].extent_est;
        for (int pd = 0; pd < pdims &&
                         static_cast<size_t>(pd) < it_n->second.size() &&
                         static_cast<size_t>(pd) < it_w->second.size();
             ++pd) {
            bool dep_on_cons = false;
            bool all_clamped_unit_stride = !grp.sites.empty();
            for (const CollectedCallSite *cs : grp.sites) {
                if (static_cast<size_t>(pd) >= cs->unfolded_args.size()) {
                    all_clamped_unit_stride = false;
                    continue;
                }
                const Expr &raw_a = cs->unfolded_args[static_cast<size_t>(pd)];
                if (!cs->any_arg_has_load && expr_uses_any_var(raw_a, cvar_set)) {
                    dep_on_cons = true;
                }
                LinearCoordPattern peeled_pat =
                    match_linear_coord(peel_pure_invariant_clamps(raw_a, se.pure_var_set), se.pure_var_set);
                if (!peeled_pat.matched || peeled_pat.div_factor != 1) {
                    all_clamped_unit_stride = false;
                }
            }
            if (!dep_on_cons || all_clamped_unit_stride) {
                continue;
            }
            auto lo_n = try_eval_estimated_i64(it_n->second[pd].min, param_scope, false, &estimate_subs);
            auto hi_n = try_eval_estimated_i64(it_n->second[pd].max, param_scope, true, &estimate_subs);
            auto lo_w = try_eval_estimated_i64(it_w->second[pd].min, param_scope, false, &estimate_subs);
            auto hi_w = try_eval_estimated_i64(it_w->second[pd].max, param_scope, true, &estimate_subs);
            if (!lo_n || !hi_n || !lo_w || !hi_w || *hi_n < *lo_n || *hi_w < *lo_w) {
                continue;
            }
            const int64_t s_n = *hi_n - *lo_n + 1;
            const int64_t s_w = *hi_w - *lo_w + 1;
            const int64_t delta_s = (std::max)(int64_t{0}, s_w - s_n);
            const int64_t prod_ext = producer_extent(dag, grp, pd, cons_ext);
            if (s_n >= 1 && s_w >= s_n && s_w < kSublinearMaxSpan &&
                static_cast<double>(delta_s) * se.in.dtune.sublinear_probe_max_growth_ratio <= kSublinearMaxSpan &&
                (grp.prod_idx < 0 || prod_ext * 2 <= cons_ext)) {
                const int ratio_q = (grp.prod_idx >= 0 && prod_ext >= 1) ?
                                        static_cast<int>(cons_ext / prod_ext) :
                                        static_cast<int>(kSublinearMaxSpan / (std::max)(int64_t{1}, delta_s));
                const int est_q = std::clamp(ratio_q, 2, 256);
                ef.is_upsample = true;
                ef.decimation_factor = std::max(ef.decimation_factor, est_q);
                ef.scale_den = std::max(ef.scale_den, est_q);
                up_flag = true;
            }
        }
    };
    if (se.probes.can_probe_win_x) {
        probe_sublinear_dim(0, se.probes.narrow_x, se.probes.wide_x, axes.upsamples_x);
    }
    if (se.probes.can_probe_win_y) {
        probe_sublinear_dim(1, se.probes.narrow_y, se.probes.wide_y, axes.upsamples_y);
    }
}

// Sets `is_pointwise` / `is_separable_x` / `is_separable_y` from the stencil spans.
void classify_edge_shape(EdgeFootprint &ef) {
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
}

// Analyzes the call sites of one target in stage `stage_index` of `node` and, for Halide Func
// producers, links the edge into the graph (`producers` / `consumers` / `incoming_edges`).
void analyze_edge(const StageEdgeInputs &se,
                  const TargetCallGroup &grp,
                  int stage_index,
                  FuncGraphInfo &dag,
                  FuncNode &node,
                  StageAnalysis &sa,
                  std::vector<int> &stride1_votes,
                  std::vector<EdgeAxisFlags> &edge_axes) {
    int pdims = grp.prod_idx >= 0 ?
                    dag.nodes[grp.prod_idx].func.dimensions() :
                    static_cast<int>(grp.sites.front()->unfolded_args.size());
    EdgeFootprint ef;
    ef.producer_idx = (grp.call_type == Call::Halide && grp.prod_idx >= 0) ?
                          static_cast<FuncId>(grp.prod_idx) :
                          kInvalidFuncId;
    ef.consumer_idx = static_cast<FuncId>(node.topo_index);
    ef.producer_name = grp.name;
    ef.consumer_name = node.name;
    ef.consumer_stage = stage_index;
    ef.call_site_count = (std::max)(1, static_cast<int>(grp.sites.size()));
    ef.stencil_span_per_dim.assign(std::max(0, pdims), 1);

    for (const CollectedCallSite *cs : grp.sites) {
        if (cs->any_arg_has_load) {
            ef.has_data_dependent_gather = true;
        }
        if (!se.rvar_set.empty()) {
            for (size_t pd_i = 0; pd_i < cs->unfolded_args.size(); ++pd_i) {
                LinearCoordPattern rpat = match_linear_coord(cs->unfolded_args[pd_i], se.rvar_set);
                if (rpat.matched && !expr_uses_any_var(cs->unfolded_args[pd_i], se.pure_var_set)) {
                    ef.binds_rvar_to_pure_dim = true;
                }
            }
        }
    }
    record_gather_dims(grp.sites, pdims, ef);
    ef.relation = edge_access_relation(dag, se, grp, sa);

    EdgeAxisFlags axes;
    apply_syntactic_coords(se, grp, pdims, node, sa, stride1_votes, ef, axes);
    apply_shift_probe(se, dag, grp, pdims, ef, axes);
    apply_sublinear_probe(se, dag, node, grp, pdims, ef, axes);
    classify_edge_shape(ef);

    if (grp.call_type != Call::Halide || grp.prod_idx < 0) {
        return;
    }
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
    if (std::find(node.producers.begin(), node.producers.end(), prod_node.name) == node.producers.end()) {
        node.producers.push_back(prod_node.name);
    }
    if (std::find(prod_node.consumers.begin(), prod_node.consumers.end(), node.name) == prod_node.consumers.end()) {
        prod_node.consumers.push_back(node.name);
    }
    node.incoming_edges.push_back(std::move(ef));
    edge_axes.push_back(axes);
}

// A single-stage pointwise Func with one producer inherits that producer's reuse lane (mapped
// through a unit-stride coordinate) and its non-wrapper RVar-producer flag.
void inherit_reuse_lane_from_sole_producer(const FuncGraphInfo &dag,
                                           const TargetCallGroup &grp,
                                           const std::set<std::string> &pure_var_set,
                                           const StageAnalysis &sa,
                                           FuncNode &node) {
    const FuncNode &pnode = dag.nodes[grp.prod_idx];
    if (pnode.has_nonwrapper_rvar_producer) {
        node.has_nonwrapper_rvar_producer = true;
    }
    if (pnode.preferred_reuse_lane_dim < 0 ||
        static_cast<size_t>(pnode.preferred_reuse_lane_dim) >= grp.sites.front()->unfolded_args.size()) {
        return;
    }
    LinearCoordPattern lpat = match_linear_coord(
        grp.sites.front()->unfolded_args[pnode.preferred_reuse_lane_dim], pure_var_set);
    if (lpat.matched && lpat.mul_factor == 1 && lpat.div_factor == 1) {
        for (size_t di = 0; di < sa.pure_dims.size(); ++di) {
            if (sa.pure_dims[di].var == lpat.pure_var && sa.pure_dims[di].extent_est >= kMinReuseLaneExtent) {
                node.preferred_reuse_lane_dim = static_cast<int>(di);
                break;
            }
        }
    }
}

// Analyzes stage `stage_index` of non-extern `dag.nodes[node_idx]`: pure dims, RVars, op counts,
// algebra, hazards, incoming edges, and the preferred stride-1 / reuse-lane axes.
void analyze_func_stage(const GraphAnalysisInputs &in,
                        int node_idx,
                        int stage_index,
                        int num_stages,
                        const std::set<std::string> &pure_var_set,
                        const std::unordered_map<std::string, DimBound> &pure_bound_by_name,
                        FuncGraphInfo &dag,
                        std::vector<EdgeAxisFlags> &edge_axes) {
    FuncNode &node = dag.nodes[node_idx];
    const Function &fn = node.func;
    const auto &f_args = fn.args();
    const int s = stage_index;
    const Definition &def = (s == 0) ? fn.definition() : fn.updates()[s - 1];
    StageAnalysis sa;
    sa.stage_index = s;
    sa.is_pure = (s == 0);
    sa.pure_dims = build_stage_pure_dims(f_args, def, sa.is_pure, pure_bound_by_name);
    sa.rvars = build_stage_rvars(def, f_args, node.root_bounds, in.param_scope, in.estimate_subs);
    std::set<std::string> rvar_set;
    for (const DimBound &rv : sa.rvars) {
        rvar_set.insert(rv.var);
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

    const int max_let_nodes = (std::max)(1, in.dtune.small_let_unfold_max_nodes);
    sa.algebra = analyze_stage_definition(node.name, f_args, def, sa.is_pure, max_let_nodes);
    const std::vector<CollectedCallSite> call_sites = collect_definition_calls(def, max_let_nodes);

    // Pure spatial parallelism: product of the extents of dims outside the RDom.
    int64_t pure_par = 1;
    for (const DimBound &pdb : sa.pure_dims) {
        pure_par = saturating_mul_i64_half_max(pure_par, std::max<int64_t>(1, pdb.extent_est));
    }
    sa.pure_parallelism_est = std::max<int64_t>(1, pure_par);
    sa.live_ssa_values = estimate_live_ssa_values(def, call_sites, visited_lets.size());

    if (!sa.is_pure) {
        analyze_update_stage_hazards_and_associativity(
            node_idx, def, f_args, rvar_set, call_sites, in.lookup_index, node, sa);
    }

    const ProbeBoxes probes = compute_probe_boxes(def, f_args, node.root_bounds, sa.rvars, in);
    const std::vector<TargetCallGroup> groups =
        group_call_sites_by_target(call_sites, node_idx, in.lookup_index, dag);
    std::vector<int> stride1_votes = seed_stride1_votes(fn, def, sa);

    const StageEdgeInputs se{in, f_args, pure_var_set, rvar_set, probes, max_let_nodes};
    for (const TargetCallGroup &grp : groups) {
        analyze_edge(se, grp, s, dag, node, sa, stride1_votes, edge_axes);
    }

    extract_ast_phase_periods_and_min_bytes(
        def, f_args, call_sites, in.dtune.max_phase_lcm_period, max_let_nodes,
        node.phase_period_per_dim, node.min_ast_elem_bytes);
    analyze_stage_operand_reuse_matrix(
        call_sites, pure_var_set, rvar_set, node_idx, in.lookup_index, sa);
    if (sa.reuse_lane_dim >= 0 &&
        static_cast<size_t>(sa.reuse_lane_dim) < stride1_votes.size()) {
        stride1_votes[static_cast<size_t>(sa.reuse_lane_dim)] += 3;
        node.preferred_reuse_lane_dim = sa.reuse_lane_dim;
    } else if (s == 0 && num_stages == 1 && sa.rvars.empty() && groups.size() == 1 &&
               groups[0].call_type == Call::Halide && groups[0].prod_idx >= 0) {
        inherit_reuse_lane_from_sole_producer(dag, groups[0], pure_var_set, sa, node);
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

// Propagates a contraction's reuse-lane axis across 1-to-1 pointwise epilogues, even when the
// epilogue also reads a broadcast scalar or bias.
void propagate_reuse_lane_through_epilogue(const FuncGraphInfo &dag, FuncNode &node) {
    if (node.preferred_reuse_lane_dim >= 0 || node.stages.size() != 1 || !node.stages[0].rvars.empty()) {
        return;
    }
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (!ef.is_pointwise) {
            continue;
        }
        const FuncId pid = ef.producer_idx != kInvalidFuncId ?
                               ef.producer_idx :
                               dag.find_node_index(ef.producer_name);
        if (const FuncNode *pn = dag.node_at(pid)) {
            if (pn->preferred_reuse_lane_dim >= 0 &&
                pn->root_bounds.size() == node.root_bounds.size()) {
                node.preferred_reuse_lane_dim = pn->preferred_reuse_lane_dim;
                break;
            }
        }
    }
}

// Steps each producer's (x, y) pyramid octave across the edge into node `i` (down for
// decimation, up for upsampling), keeping the coarsest result as node `i`'s octave.
void propagate_pyramid_octave(int i,
                              const std::vector<EdgeAxisFlags> &edge_axes,
                              std::vector<std::pair<int, int>> &node_octaves_xy,
                              FuncGraphInfo &dag) {
    FuncNode &node = dag.nodes[i];
    int best_ox = 0;
    int best_oy = 0;
    bool has_spatial_edge = false;
    for (size_t e_idx = 0; e_idx < node.incoming_edges.size(); ++e_idx) {
        const EdgeFootprint &ef = node.incoming_edges[e_idx];
        const FuncId pid = ef.producer_idx != kInvalidFuncId ?
                               ef.producer_idx :
                               dag.find_node_index(ef.producer_name);
        if (dag.node_at(pid) == nullptr) {
            continue;
        }
        if (ef.has_data_dependent_gather && !ef.is_downsample && !ef.is_upsample) {
            continue;
        }
        has_spatial_edge = true;
        auto [pox, poy] = node_octaves_xy[static_cast<size_t>(pid)];
        int step = std::max(1, int_log2_floor(std::max(2, ef.decimation_factor)));
        const EdgeAxisFlags &axes = edge_axes[e_idx];
        const bool dec_x = axes.decimates_x;
        const bool dec_y = axes.decimates_y;
        const bool up_x = axes.upsamples_x;
        const bool up_y = axes.upsamples_y;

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
    node.pyramid_octave = std::max(node_octaves_xy[i].first, node_octaves_xy[i].second);
    dag.max_pyramid_depth = std::max(dag.max_pyramid_depth, node.pyramid_octave);
}

// Widens the alignment quanta to each spatial dim's modular phase period.
void fold_phase_periods_into_align_quanta(FuncNode &node) {
    if (!node.phase_period_per_dim.empty() && node.phase_period_per_dim[0] > 1) {
        node.align_quantum_x = std::min(kMaxAlignQuantum, std::lcm(node.align_quantum_x, node.phase_period_per_dim[0]));
    }
    if (node.phase_period_per_dim.size() >= 2 && node.phase_period_per_dim[1] > 1) {
        node.align_quantum_y = std::min(kMaxAlignQuantum, std::lcm(node.align_quantum_y, node.phase_period_per_dim[1]));
    }
}

// Records scalar parameters and buffer `.extent.` symbols that govern loop trip counts,
// coordinate divisions/moduli, or predicates so `GuardSynthesizer` never traverses ASTs, plus
// `estimated_int_scalar_bounds` for integer scalar Params in `RDom` or `clamp` bounds.
void collect_structural_params(FuncGraphInfo &dag) {
    std::map<std::string, int64_t> int_scalar_est_by_name;
    for (const Argument &arg : dag.inferred_args) {
        if (arg.name.empty() || arg.name == "__user_context" || arg.is_buffer() ||
            (!arg.type.is_int() && !arg.type.is_uint()) || arg.type.is_bool() ||
            !arg.argument_estimates.scalar_estimate.defined()) {
            continue;
        }
        auto sub_it = dag.estimate_substitutions.find(arg.name);
        const Expr &est_e = (sub_it != dag.estimate_substitutions.end()) ?
                                sub_it->second :
                                arg.argument_estimates.scalar_estimate;
        if (auto v = try_eval_const_i64(est_e)) {
            int_scalar_est_by_name[arg.name] = *v;
        }
    }

    auto record_estimated_scalar_var = [&](const Variable *v) {
        if (!v || !v->param.defined() || v->param.is_buffer()) {
            return;
        }
        auto it = int_scalar_est_by_name.find(v->param.name());
        if (it != int_scalar_est_by_name.end()) {
            dag.estimated_int_scalar_bounds[v->param.name()] = it->second;
        }
    };
    auto record_estimated_scalars_in_expr = [&](const Expr &e) {
        if (!e.defined() || int_scalar_est_by_name.empty()) {
            return;
        }
        std::unordered_set<const IRNode *> seen;
        visit_with(
            e,
            [&](auto *, const Variable *v) { record_estimated_scalar_var(v); },
            [&](auto *self, const Let *lt) {
                if (seen.insert(lt).second) {
                    self->visit_base(lt);
                }
            });
    };
    auto is_pure_param_bound_expr = [&](const Expr &e, const std::set<std::string> &loop_vars) {
        if (!e.defined()) {
            return false;
        }
        if (expr_uses_any_var(e, loop_vars)) {
            return false;
        }
        Scope<int> let_loads;
        return !expr_has_data_load(e, let_loads);
    };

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
    auto scan_expr = [&](const Expr &root, bool in_rdom_or_div, const std::set<std::string> &loop_vars) {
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
            [&](auto *self, const Min *op) {
                if (!visited.insert(op).second) return;
                if (!int_scalar_est_by_name.empty() && (op->type.is_int() || op->type.is_uint())) {
                    if (const Max *mx = op->a.as<Max>()) {
                        for (const Expr &cand : {mx->a, mx->b, op->b}) {
                            if (is_pure_param_bound_expr(cand, loop_vars)) {
                                record_estimated_scalars_in_expr(cand);
                            }
                        }
                    } else if (const Max *mx2 = op->b.as<Max>()) {
                        for (const Expr &cand : {op->a, mx2->a, mx2->b}) {
                            if (is_pure_param_bound_expr(cand, loop_vars)) {
                                record_estimated_scalars_in_expr(cand);
                            }
                        }
                    }
                }
                self->visit_base(op);
            },
            [&](auto *self, const Max *op) {
                if (!visited.insert(op).second) return;
                if (!int_scalar_est_by_name.empty() && (op->type.is_int() || op->type.is_uint())) {
                    if (const Min *mn = op->a.as<Min>()) {
                        for (const Expr &cand : {mn->a, mn->b, op->b}) {
                            if (is_pure_param_bound_expr(cand, loop_vars)) {
                                record_estimated_scalars_in_expr(cand);
                            }
                        }
                    } else if (const Min *mn2 = op->b.as<Min>()) {
                        for (const Expr &cand : {op->a, mn2->a, mn2->b}) {
                            if (is_pure_param_bound_expr(cand, loop_vars)) {
                                record_estimated_scalars_in_expr(cand);
                            }
                        }
                    }
                }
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
        const auto &f_args = fn.func.args();
        auto scan_def = [&](const Definition &def) {
            if (!def.defined()) return;
            std::set<std::string> loop_vars(f_args.begin(), f_args.end());
            for (const ReductionVariable &rv : def.schedule().rvars()) {
                loop_vars.insert(rv.var);
            }
            for (const ReductionVariable &rv : def.schedule().rvars()) {
                scan_expr(rv.min, true, loop_vars);
                scan_expr(rv.extent, true, loop_vars);
                record_estimated_scalars_in_expr(rv.min);
                record_estimated_scalars_in_expr(rv.extent);
            }
            for (const Expr &v : def.values()) {
                scan_expr(v, false, loop_vars);
            }
            for (const Expr &a : def.args()) {
                scan_expr(a, false, loop_vars);
            }
            if (def.predicate().defined()) {
                scan_expr(def.predicate(), true, loop_vars);
            }
        };
        scan_def(fn.func.definition());
        for (const Definition &u : fn.func.updates()) {
            scan_def(u);
        }
    }
}

void populate_resolved_graph_indices(FuncGraphInfo &dag) {
    dag.rebuild_index_links();
}

}  // namespace

void FuncGraphInfo::rebuild_index_links() {
    name_to_index.clear();
    for (size_t i = 0; i < nodes.size(); ++i) {
        nodes[i].topo_index = static_cast<int>(i);
        if (!nodes[i].name.empty()) {
            name_to_index[nodes[i].name] = static_cast<int>(i);
        }
    }

    for (size_t i = 0; i < nodes.size(); ++i) {
        FuncNode &node = nodes[i];
        const FuncId self_id = static_cast<FuncId>(i);

        node.producer_indices.clear();
        node.producer_indices.reserve(node.producers.size());
        for (const std::string &pname : node.producers) {
            const FuncId pid = find_node_index(pname);
            if (pid != kInvalidFuncId && pid != self_id) {
                node.producer_indices.push_back(pid);
            }
        }
        std::sort(node.producer_indices.begin(), node.producer_indices.end());
        node.producer_indices.erase(
            std::unique(node.producer_indices.begin(), node.producer_indices.end()),
            node.producer_indices.end());

        node.consumer_indices.clear();
        node.consumer_indices.reserve(node.consumers.size());
        for (const std::string &cname : node.consumers) {
            const FuncId cid = find_node_index(cname);
            if (cid != kInvalidFuncId && cid != self_id) {
                node.consumer_indices.push_back(cid);
            }
        }
        std::sort(node.consumer_indices.begin(), node.consumer_indices.end());
        node.consumer_indices.erase(
            std::unique(node.consumer_indices.begin(), node.consumer_indices.end()),
            node.consumer_indices.end());

        for (EdgeFootprint &ef : node.incoming_edges) {
            ef.consumer_idx = !ef.consumer_name.empty() ?
                                  find_node_index(ef.consumer_name) :
                                  self_id;
            if (ef.consumer_idx == kInvalidFuncId) {
                ef.consumer_idx = self_id;
            }
            if (!ef.producer_name.empty()) {
                ef.producer_idx = find_node_index(ef.producer_name);
            } else if (ef.producer_idx < 0 ||
                       static_cast<size_t>(ef.producer_idx) >= nodes.size()) {
                ef.producer_idx = kInvalidFuncId;
            }
        }
    }
}

const char *to_string(CutReason r) {
    switch (r) {
    case CutReason::None:
        return "";
    case CutReason::PipelineOutput:
        return "pipeline_output";
    case CutReason::ExternStage:
        return "extern_stage";
    case CutReason::HostOnlyType:
        return "host_only_type";
    case CutReason::HistogramScatter:
        return "histogram_scatter";
    case CutReason::ScatterConsumerRoot:
        return "scatter_consumer_root";
    case CutReason::SequentialRecurrence:
        return "sequential_recurrence";
    case CutReason::SlicePyramidSink:
        return "slice_pyramid_sink";
    case CutReason::MultiscaleBoundary:
        return "multiscale_boundary";
    case CutReason::DataDependentGather:
        return "data_dependent_gather";
    case CutReason::CoarseUpsampleSource:
        return "coarse_upsample_source";
    case CutReason::TinyInvariantTable:
        return "tiny_invariant_table";
    case CutReason::LargeFuncGraphPartition:
        return "large_func_graph_partition";
    case CutReason::GpuSubgraphPartition:
        return "gpu_subgraph_partition";
    case CutReason::IsolatedSink:
        return "isolated_sink";
    case CutReason::SharedAcrossSubgraphs:
        return "shared_across_subgraphs";
    }
    return "";
}

Expr substitute_argument_estimates_safe(const std::map<std::string, Expr> &subs,
                                        const Expr &e,
                                        bool simplify_if_changed) {
    if (!e.defined() || subs.empty()) {
        return e;
    }

    Scope<> shadowed_lets;
    int shadowed_depth = 0;
    std::unordered_set<const IRNode *> clean_subtrees;
    std::function<bool(const Expr &)> uses_unshadowed_sub = [&](const Expr &cur) -> bool {
        if (!cur.defined()) {
            return false;
        }
        if (shadowed_depth == 0 && clean_subtrees.find(cur.get()) != clean_subtrees.end()) {
            return false;
        }
        bool hit = false;
        visit_with(
            cur,
            [&](auto *, const Let *op) {
                if (uses_unshadowed_sub(op->value)) {
                    hit = true;
                    return;
                }
                ScopedBinding<> bind(shadowed_lets, op->name);
                ++shadowed_depth;
                if (uses_unshadowed_sub(op->body)) {
                    hit = true;
                }
                --shadowed_depth;
            },
            [&](auto *, const Variable *op) {
                if (!shadowed_lets.contains(op->name)) {
                    auto it = subs.find(op->name);
                    if (it != subs.end() && it->second.defined() && it->second.type() == op->type) {
                        hit = true;
                    }
                }
            },
            [&](auto *self, const auto *op) {
                if (!hit) {
                    self->visit_base(op);
                }
            });
        if (!hit && shadowed_depth == 0) {
            clean_subtrees.insert(cur.get());
        }
        return hit;
    };

    if (!uses_unshadowed_sub(e)) {
        return e;
    }

    std::unordered_set<std::string> seen_let_names;
    Scope<std::string> let_renames;
    int rename_uid = 0;
    std::function<Expr(const Expr &)> rewrite = [&](const Expr &cur) -> Expr {
        if (!cur.defined()) {
            return cur;
        }
        return mutate_with(
            cur,
            [&](auto *, const Let *op) -> Expr {
                Expr new_val = rewrite(op->value);
                std::string new_name = op->name;
                if (!seen_let_names.insert(new_name).second || subs.find(new_name) != subs.end()) {
                    do {
                        new_name = op->name + "__pg" + std::to_string(++rename_uid);
                    } while (!seen_let_names.insert(new_name).second ||
                             subs.find(new_name) != subs.end());
                }
                ScopedBinding<std::string> bind(let_renames, op->name, new_name);
                Expr new_body = rewrite(op->body);
                if (new_name == op->name && new_val.same_as(op->value) && new_body.same_as(op->body)) {
                    return Expr(op);
                }
                return Let::make(new_name, std::move(new_val), std::move(new_body));
            },
            [&](auto *, const Variable *op) -> Expr {
                if (let_renames.contains(op->name)) {
                    const std::string &rn = let_renames.get(op->name);
                    return (rn == op->name) ?
                               Expr(op) :
                               Variable::make(op->type, rn, op->image, op->param, op->reduction_domain);
                }
                auto it = subs.find(op->name);
                if (it != subs.end() && it->second.defined() && it->second.type() == op->type) {
                    return it->second;
                }
                return Expr(op);
            });
    };

    Expr out = rewrite(e);
    return (simplify_if_changed && !out.same_as(e)) ? simplify(out) : out;
}

std::map<std::string, Expr> build_argument_estimate_substitutions(
    const std::vector<Argument> &inferred_args) {
    std::map<std::string, Expr> subs;
    for (const Argument &arg : inferred_args) {
        if (arg.name.empty() || arg.name == "__user_context" || arg.is_buffer()) {
            continue;
        }
        const Expr &est = arg.argument_estimates.scalar_estimate;
        if (!est.defined() || arg.type.is_handle()) {
            continue;
        }
        if (arg.type.is_int() || arg.type.is_uint() || arg.type.is_float() ||
            arg.type.is_bfloat() || arg.type.is_bool()) {
            subs[arg.name] = simplify(cast(arg.type, est));
        }
    }
    if (!subs.empty()) {
        for (auto &[_, val] : subs) {
            val = substitute_argument_estimates_safe(subs, val, /*simplify_if_changed=*/true);
        }
    }
    for (const Argument &arg : inferred_args) {
        if (arg.name.empty() || arg.name == "__user_context" || !arg.is_buffer()) {
            continue;
        }
        const Region &buf_ests = arg.argument_estimates.buffer_estimates;
        for (size_t d = 0; d < buf_ests.size(); ++d) {
            if (buf_ests[d].min.defined()) {
                Expr m = substitute_argument_estimates_safe(subs, buf_ests[d].min, /*simplify_if_changed=*/true);
                subs[arg.name + ".min." + std::to_string(d)] = simplify(cast<int>(m));
            }
            if (buf_ests[d].extent.defined()) {
                Expr e = substitute_argument_estimates_safe(subs, buf_ests[d].extent, /*simplify_if_changed=*/true);
                subs[arg.name + ".extent." + std::to_string(d)] = simplify(cast<int>(e));
            }
        }
    }
    return subs;
}

FuncGraphInfo analyze_program_graph(const Pipeline &pipeline,
                                    const FuncGraphConfig &dtune) {
    user_assert(pipeline.defined()) << "analyze_program_graph: pipeline is undefined\n";

    FuncGraphInfo dag;
    Pipeline mutable_pipe = pipeline;
    dag.inferred_args = mutable_pipe.infer_arguments();
    dag.estimate_substitutions = build_argument_estimate_substitutions(dag.inferred_args);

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

    Scope<Interval> param_scope =
        build_parameter_scope(outputs, pipeline.requirements(), dtune, dag.estimate_substitutions);
    FuncValueBounds const_func_val_bounds =
        build_safe_func_value_bounds(order, env, dtune.value_bounds_max_func_graph_nodes);
    FuncValueBounds est_func_val_bounds = build_estimated_func_value_bounds(
        order, env, const_func_val_bounds, dag.estimate_substitutions, dag.estimated_func_value_bounds);

    propagate_root_bounds_backward(
        order, dtune, param_scope, const_func_val_bounds, est_func_val_bounds, dag);

    const GraphAnalysisInputs in{
        param_scope, est_func_val_bounds, dag.estimate_substitutions, dtune, lookup_index};
    std::vector<std::pair<int, int>> node_octaves_xy(num_nodes, {0, 0});
    std::vector<std::vector<EdgeAxisFlags>> edge_axes(num_nodes);

    for (int i = 0; i < num_nodes; ++i) {
        FuncNode &node = dag.nodes[i];
        const Function &fn = node.func;
        detect_64bit_types_in_func_node(node);
        detect_output_layout(node);

        if (node.is_extern) {
            analyze_extern_func_node(i, lookup_index, dag, edge_axes[i]);
        } else {
            const auto &f_args = fn.args();
            const std::set<std::string> pure_var_set(f_args.begin(), f_args.end());
            std::unordered_map<std::string, DimBound> pure_bound_by_name;
            for (const DimBound &db : node.root_bounds) {
                pure_bound_by_name[db.var] = db;
            }
            const int num_stages = 1 + static_cast<int>(fn.updates().size());
            node.stages.reserve(num_stages);
            for (int s = 0; s < num_stages; ++s) {
                analyze_func_stage(in, i, s, num_stages, pure_var_set, pure_bound_by_name, dag, edge_axes[i]);
            }
        }

        propagate_reuse_lane_through_epilogue(dag, node);
        fold_phase_periods_into_align_quanta(node);
        propagate_pyramid_octave(i, edge_axes[i], node_octaves_xy, dag);
    }

    mark_round_up_safe_funcs(param_scope, const_func_val_bounds, dag);
    collect_structural_params(dag);
    populate_resolved_graph_indices(dag);
    return dag;
}

void partition_for_hardware(const Target &target,
                            const HardwareProfile &hw,
                            const TuningConfig &tuning,
                            FuncGraphInfo &dag) {
    dag.subgraphs.clear();
    for (FuncNode &node : dag.nodes) {
        node.is_structural_cut = false;
        node.cut_reason = CutReason::None;
        node.subgraph_id = 0;
        node.has_slice_independent_pyramid = false;
        node.prefer_inline = false;
        node.recompute_ns = 0.0;
        node.materialize_ns = 0.0;
    }

    solve_fusion_cuts(target, hw, tuning, dag);
    mark_cheaper_to_recompute(target, hw, dag, tuning);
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
        const FuncId mid_idx = ef.producer_idx != kInvalidFuncId ?
                                   ef.producer_idx :
                                   dag.find_node_index(ef.producer_name);
        if (mid_idx == producer_idx ||
            (mid_idx == kInvalidFuncId && !pnode.name.empty() && ef.producer_name == pnode.name)) {
            accumulated = accumulated.has_value() ?
                              AccessRelation::unify(*accumulated, ef.relation) :
                              ef.relation;
            continue;
        }
        if (mid_idx <= producer_idx || mid_idx >= consumer_idx) {
            continue;
        }
        AccessRelation upstream = compose_effective_edge_relation_memo(dag, producer_idx, mid_idx, memo);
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
