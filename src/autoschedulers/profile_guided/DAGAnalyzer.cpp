#include "DAGAnalyzer.h"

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
namespace PGAS {

namespace {

constexpr int64_t kDefaultSpatialExtent = 1024;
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
                               int64_t default_spatial_ext = kDefaultSpatialExtent) {
    if (var == "rgba") {
        return 4;
    }
    if (is_channel_dim_name(var)) {
        return 3;
    }
    if ((var == "n" || var == "b" || var == "batch") && dim_idx >= 2) {
        return 4;
    }
    if (total_dims == 3 && dim_idx == 2) {
        return 3;
    }
    if (total_dims >= 4 && dim_idx >= 2) {
        return 16;
    }
    return default_spatial_ext;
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
                                      int64_t default_spatial_ext = kDefaultSpatialExtent) {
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
                    int64_t ext_v = (d == 2 && dims == 3) ? 3 : default_spatial_ext;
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
                                             const std::map<std::string, Function> &env) {
    if (order.size() <= 48) {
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

Expr unfold_small_lets(const Expr &e, const std::map<std::string, Expr> &let_env) {
    if (!e.defined()) {
        return e;
    }
    return mutate_with(
        e,
        [&](auto *self, const Let *op) -> Expr {
            Expr new_val = self->mutate(op->value);
            if (expr_node_count_bounded(new_val, 32) <= 32) {
                std::map<std::string, Expr> next_env = let_env;
                next_env[op->name] = new_val;
                return unfold_small_lets(op->body, next_env);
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

Expr unfold_small_lets(const Expr &e) {
    std::map<std::string, Expr> empty_env;
    return unfold_small_lets(e, empty_env);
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
    std::vector<Expr> unfolded_args;
    bool any_arg_has_load = false;
};

void collect_stage_calls(const Expr &root_expr,
                         std::vector<CollectedCallSite> &sites) {
    if (!root_expr.defined()) {
        return;
    }
    Expr unfolded = unfold_small_lets(root_expr);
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
                site.unfolded_args = op->args;
                for (const Expr &a : op->args) {
                    if (expr_has_data_load(a, let_load_scope)) {
                        site.any_arg_has_load = true;
                    }
                }
                sites.push_back(std::move(site));
            }
        }
    } collector(let_load_scope, sites);

    collector(unfolded);
}

bool detect_matrix_multiply(const StageAnalysis &sa,
                            const Definition &def,
                            const std::vector<std::string> &func_args) {
    if (sa.is_pure || sa.has_scatter_store || sa.has_sequential_self_dep) {
        return false;
    }
    if (sa.pure_dims.size() < 2 || sa.rvars.size() != 1) {
        return false;
    }
    if (sa.rvar_is_associative.empty() || !sa.rvar_is_associative[0]) {
        return false;
    }

    const std::string &rvar_name = sa.rvars[0].var;
    std::set<std::string> candidate_vars(func_args.begin(), func_args.end());
    candidate_vars.insert(rvar_name);

    auto strip_casts = [](Expr e) -> Expr {
        while (const Cast *c = e.as<Cast>()) {
            e = c->value;
        }
        return e;
    };

    bool found_gemm_mul = false;
    for (const Expr &raw_val : def.values()) {
        Expr val = unfold_small_lets(raw_val);
        visit_with(val, [&](auto *self, const Mul *mul) {
            Expr lhs = strip_casts(mul->a);
            Expr rhs = strip_casts(mul->b);
            const Call *ca = lhs.as<Call>();
            const Call *cb = rhs.as<Call>();
            if (ca && cb &&
                (ca->call_type == Call::Halide || ca->call_type == Call::Image) &&
                (cb->call_type == Call::Halide || cb->call_type == Call::Image)) {
                std::set<std::string> vars_a;
                std::set<std::string> vars_b;
                collect_free_vars(lhs, candidate_vars, vars_a);
                collect_free_vars(rhs, candidate_vars, vars_b);
                if (vars_a.count(rvar_name) > 0 && vars_b.count(rvar_name) > 0) {
                    bool has_exclusive_a = false;
                    bool has_exclusive_b = false;
                    for (const std::string &v : vars_a) {
                        if (v != rvar_name && vars_b.count(v) == 0) {
                            has_exclusive_a = true;
                        }
                    }
                    for (const std::string &v : vars_b) {
                        if (v != rvar_name && vars_a.count(v) == 0) {
                            has_exclusive_b = true;
                        }
                    }
                    if (has_exclusive_a && has_exclusive_b) {
                        found_gemm_mul = true;
                    }
                }
            }
            self->visit_base(mul);
        });
    }
    return found_gemm_mul;
}

int int_log2_floor(int v) {
    int lg = 0;
    while (v >= 2) {
        v >>= 1;
        ++lg;
    }
    return lg;
}

}  // namespace

DAGInfo analyze_dag(const Pipeline &pipeline,
                    const Target &target,
                    const HardwareProfile &hw,
                    const PGASTuningConfig &tuning) {
    (void)target;
    user_assert(pipeline.defined()) << "analyze_dag: pipeline is undefined\n";

    DAGInfo dag;
    Pipeline mutable_pipe = pipeline;
    dag.inferred_args = mutable_pipe.infer_arguments();

    std::vector<Function> outputs;
    std::set<std::string> output_names;
    for (const Func &out_func : pipeline.outputs()) {
        outputs.push_back(out_func.function());
        output_names.insert(out_func.name());
    }

    // Match Pipeline::get_func(index) environment and topological ordering 1-to-1.
    std::map<std::string, Function> env;
    for (const Function &f : outputs) {
        std::map<std::string, Function> more_funcs = find_transitive_calls(f);
        env.insert(more_funcs.begin(), more_funcs.end());
    }
    std::vector<std::string> order = topological_order(outputs, env);

    const int num_nodes = static_cast<int>(order.size());
    dag.nodes.resize(num_nodes);
    std::unordered_map<std::string, int> lookup_index;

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
        node.is_wrapper = (fn.is_wrapper() != nullptr) || (fn.origin_name() != fn.name());
        node.output_types = fn.output_types();
        node.num_tuple_elements = std::max(1, static_cast<int>(node.output_types.size()));

        int bpp = 0;
        for (const Type &t : node.output_types) {
            bpp += std::max(1, t.bytes());
        }
        node.bytes_per_point = bpp > 0 ? bpp : 4;

        dag.name_to_index[node.name] = i;
        lookup_index[node.name] = i;
        lookup_index[order[i]] = i;
    }

    const int64_t default_spatial_ext = std::max<int64_t>(1, tuning.dag.default_spatial_extent);
    Scope<Interval> param_scope = build_parameter_scope(outputs, pipeline.requirements(), default_spatial_ext);
    FuncValueBounds func_val_bounds = build_safe_func_value_bounds(order, env);

    // Propagate bounds from outputs backward to producers in reverse topological order.
    std::map<std::string, Box> required_boxes;
    for (int i = num_nodes - 1; i >= 0; --i) {
        FuncNode &node = dag.nodes[i];
        const Function &fn = node.func;
        const auto &f_args = fn.args();
        const int dims = static_cast<int>(f_args.size());
        node.root_bounds.resize(dims);

        const auto &sched_bounds = fn.schedule().bounds();
        const auto &sched_estimates = fn.schedule().estimates();
        const auto &out_bufs = fn.output_buffers();
        auto req_it = required_boxes.find(node.name);
        if (req_it == required_boxes.end() && order[i] != node.name) {
            req_it = required_boxes.find(order[i]);
        }

        // Also inspect update LHS boxes_provided to bound scatter/LUT producers when consumer uses gather.
        Box update_provided_box;
        if (!node.is_extern && !fn.updates().empty()) {
            for (const Definition &upd : fn.updates()) {
                Scope<Interval> upd_scope;
                upd_scope.set_containing_scope(&param_scope);
                for (const ReductionVariable &rv : upd.schedule().rvars()) {
                    int64_t rmin = try_eval_estimated_i64(rv.min, param_scope, false).value_or(0);
                    int64_t rext = std::max<int64_t>(1, try_eval_estimated_i64(rv.extent, param_scope, true).value_or(16));
                    upd_scope.push(rv.var, Interval(clamp_i32_expr(rmin), clamp_i32_expr(rmin + rext - 1)));
                }
                Box b(upd.args().size());
                for (size_t d = 0; d < upd.args().size(); ++d) {
                    b[d] = bounds_of_expr_in_scope(upd.args()[d], upd_scope, func_val_bounds);
                }
                merge_boxes(update_provided_box, b);
            }
        }

        for (int d = 0; d < dims; ++d) {
            const std::string &var = f_args[d];
            DimBound db;
            db.var = var;
            db.is_rvar = false;

            std::optional<int64_t> resolved_min;
            std::optional<int64_t> resolved_ext;
            bool min_is_const = false;
            bool ext_is_const = false;

            // 1. Explicit Func::bound().
            auto sb_it = sched_bounds.find(var);
            if (sb_it != sched_bounds.end()) {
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

            // 2. Output buffer constraints / bound buffers.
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
                        } else if (auto em = try_eval_estimated_i64(ob.min_constraint(d), param_scope, false)) {
                            resolved_min = *em;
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

            // 3. Explicit Func::set_estimate() or OutputImageParam estimates (last wins).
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

            // 4. Propagated boxes_required from downstream consumers.
            if ((!resolved_min || !resolved_ext) && req_it != required_boxes.end() &&
                static_cast<size_t>(d) < req_it->second.size()) {
                const Interval &iv = req_it->second[d];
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
            }

            // 5. Update boxes_provided fallback (e.g., histogram bins [0, 255]).
            if ((!resolved_min || !resolved_ext) && static_cast<size_t>(d) < update_provided_box.size()) {
                const Interval &iv = update_provided_box[d];
                auto pmin = try_eval_estimated_i64(iv.min, param_scope, false);
                auto pmax = try_eval_estimated_i64(iv.max, param_scope, true);
                if (pmin && pmax && *pmax >= *pmin && (*pmax - *pmin + 1) <= kMaxSaneDimExtent) {
                    if (!resolved_min) {
                        resolved_min = *pmin;
                    }
                    if (!resolved_ext) {
                        resolved_ext = *pmax - *pmin + 1;
                    }
                }
            }

            db.min_est = resolved_min.value_or(0);
            db.extent_est = std::clamp<int64_t>(
                resolved_ext.value_or(default_extent_for_dim(var, d, dims, default_spatial_ext)),
                1,
                kMaxSaneDimExtent);
            db.is_constant = (min_is_const && ext_is_const);
            node.root_bounds[d] = db;
        }

        int64_t pts = 1;
        for (const DimBound &db : node.root_bounds) {
            pts = saturating_mul_i64(pts, std::max<int64_t>(1, db.extent_est));
        }
        node.estimated_root_points = std::max<int64_t>(1, pts);
        node.estimated_root_bytes = std::max<int64_t>(
            node.bytes_per_point, saturating_mul_i64(node.estimated_root_points, node.bytes_per_point));

        // Propagate boxes_required through all stages of this node to its producers.
        Scope<Interval> pure_scope;
        pure_scope.set_containing_scope(&param_scope);
        for (const DimBound &db : node.root_bounds) {
            pure_scope.push(db.var, Interval(clamp_i32_expr(db.min_est),
                                             clamp_i32_expr(db.min_est + db.extent_est - 1)));
        }

        auto propagate_def_boxes = [&](const Definition &def) {
            if (!def.defined()) {
                return;
            }
            Scope<Interval> stage_scope;
            stage_scope.set_containing_scope(&pure_scope);
            for (const ReductionVariable &rv : def.schedule().rvars()) {
                int64_t rmin = try_eval_estimated_i64(rv.min, stage_scope, false).value_or(0);
                int64_t rext = std::max<int64_t>(
                    1, try_eval_estimated_i64(rv.extent, stage_scope, true).value_or(16));
                stage_scope.push(rv.var, Interval(clamp_i32_expr(rmin),
                                                  clamp_i32_expr(rmin + rext - 1)));
            }
            for (const Expr &v : def.values()) {
                if (v.defined()) {
                    merge_box_map(required_boxes, boxes_required(v, stage_scope, func_val_bounds));
                }
            }
            for (const Expr &a : def.args()) {
                if (a.defined()) {
                    merge_box_map(required_boxes, boxes_required(a, stage_scope, func_val_bounds));
                }
            }
            if (def.predicate().defined()) {
                merge_box_map(required_boxes, boxes_required(def.predicate(), stage_scope, func_val_bounds));
            }
        };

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
                            int64_t def_ext = default_extent_for_dim(prod_fn.args()[pd], pd, prod_fn.dimensions());
                            fallback_box[pd] = Interval(clamp_i32_expr(0), clamp_i32_expr(def_ext - 1));
                        }
                    }
                    std::map<std::string, Box> single_map{{prod_fn.name(), fallback_box}};
                    merge_box_map(required_boxes, single_map);
                }
            }
        } else {
            propagate_def_boxes(fn.definition());
            for (const Definition &upd : fn.updates()) {
                propagate_def_boxes(upd);
            }
        }
    }

    // Track per-axis pyramid octave (oct_x, oct_y) so separable downx + downy = 1 octave.
    std::vector<std::pair<int, int>> node_octaves_xy(num_nodes, {0, 0});
    std::vector<std::vector<std::pair<bool, bool>>> edge_decimates_xy(num_nodes);
    std::vector<std::vector<std::pair<bool, bool>>> edge_upsamples_xy(num_nodes);

    // Analyze stages, OpCounts, EdgeFootprints, motifs, channels, and pyramid octaves.
    for (int i = 0; i < num_nodes; ++i) {
        FuncNode &node = dag.nodes[i];
        const Function &fn = node.func;
        const auto &f_args = fn.args();
        std::set<std::string> pure_var_set(f_args.begin(), f_args.end());
        std::unordered_map<std::string, DimBound> pure_bound_by_name;
        for (const DimBound &db : node.root_bounds) {
            pure_bound_by_name[db.var] = db;
        }

        // Detect explicit interleaved output buffer stride constraints (e.g., stride(0)>1, stride(c)==1).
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
            StageAnalysis sa;
            sa.stage_index = 0;
            sa.is_pure = true;
            sa.pure_dims = node.root_bounds;
            sa.motif = StageMotif::ExternStage;
            sa.ops.stores = node.num_tuple_elements;

            std::unordered_set<const IRNode *> visited_lets;
            if (fn.extern_definition_proxy_expr().defined()) {
                count_expr_ops(fn.extern_definition_proxy_expr(), sa.ops, visited_lets);
            }
            for (const ExternFuncArgument &ext_arg : fn.extern_arguments()) {
                if (ext_arg.is_expr() && ext_arg.expr.defined()) {
                    count_expr_ops(ext_arg.expr, sa.ops, visited_lets);
                } else if (ext_arg.is_func() && ext_arg.func.defined()) {
                    sa.ops.loads += 1;
                    Function prod_fn(ext_arg.func);
                    auto pit = lookup_index.find(prod_fn.name());
                    if (pit != lookup_index.end() && pit->second != i) {
                        FuncNode &prod_node = dag.nodes[pit->second];
                        if (std::find(node.producers.begin(), node.producers.end(), prod_node.name) ==
                            node.producers.end()) {
                            node.producers.push_back(prod_node.name);
                        }
                        if (std::find(prod_node.consumers.begin(), prod_node.consumers.end(), node.name) ==
                            prod_node.consumers.end()) {
                            prod_node.consumers.push_back(node.name);
                        }
                        EdgeFootprint ef;
                        ef.producer_name = prod_node.name;
                        ef.consumer_name = node.name;
                        ef.consumer_stage = 0;
                        ef.is_pointwise = false;
                        ef.stencil_span_per_dim.assign(prod_fn.dimensions(), 1);
                        node.incoming_edges.push_back(std::move(ef));
                        edge_decimates_xy[i].push_back({false, false});
                        edge_upsamples_xy[i].push_back({false, false});
                    }
                }
            }
            node.stages.push_back(std::move(sa));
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
                std::vector<CollectedCallSite> call_sites;
                for (const Expr &v : def.values()) {
                    collect_stage_calls(v, call_sites);
                }
                for (const Expr &a : def.args()) {
                    collect_stage_calls(a, call_sites);
                }
                if (def.predicate().defined()) {
                    collect_stage_calls(def.predicate(), call_sites);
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

                // Update-specific analyses: sequential self-dependencies, scatter stores, associativity.
                if (!sa.is_pure) {
                    std::vector<Expr> unfolded_lhs;
                    unfolded_lhs.reserve(def.args().size());
                    for (const Expr &a : def.args()) {
                        unfolded_lhs.push_back(unfold_small_lets(a));
                    }

                    // Check self-calls on RHS for RVar-shifted sequential recurrences (e.g. iir_blur, CDF).
                    for (const CollectedCallSite &cs : call_sites) {
                        if (cs.call_type != Call::Halide) {
                            continue;
                        }
                        auto cit = lookup_index.find(cs.target_name);
                        if ((cit != lookup_index.end() && cit->second == i) || cs.target_name == node.name) {
                            size_t n_cmp = std::min(unfolded_lhs.size(), cs.unfolded_args.size());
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

                    // Check LHS args for scatter stores (e.g. hist(clamp(in(x), 0, 255)) += 1).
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
                        bool is_matching_pure_var =
                            (v && !v->param.defined() && !v->reduction_domain.defined() &&
                             d < f_args.size() && v->name == f_args[d]);
                        if (is_matching_pure_var || is_const(lhs_a)) {
                            continue;
                        }
                        if (expr_has_data_load(lhs_a, empty_let_scope)) {
                            sa.has_scatter_store = true;
                            break;
                        }
                        if (!sa.has_sequential_self_dep && any_impure_rvar &&
                            expr_uses_any_var(lhs_a, rvar_set)) {
                            sa.has_scatter_store = true;
                            break;
                        }
                    }

                    // Prove associativity across RVars.
                    if (!sa.rvars.empty()) {
                        AssociativeOp assoc = prove_associativity(fn.name(), def.args(), def.values());
                        sa.rvar_is_associative.resize(sa.rvars.size(), false);
                        for (size_t rv_i = 0; rv_i < sa.rvars.size(); ++rv_i) {
                            bool can_assoc = assoc.associative() && !sa.has_sequential_self_dep &&
                                             (sa.rvars.size() == 1 || rv_i + 1 == sa.rvars.size() ||
                                              assoc.commutative());
                            sa.rvar_is_associative[rv_i] = can_assoc;
                        }
                    }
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

                bool stage_any_downsample = false;
                bool stage_any_upsample = false;
                bool stage_any_sep_x = false;
                bool stage_any_sep_y = false;
                bool stage_any_2d_stencil = false;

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
                    ef.stencil_span_per_dim.assign(std::max(0, pdims), 1);

                    bool dec_x = false;
                    bool dec_y = false;
                    bool up_x = false;
                    bool up_y = false;

                    for (const CollectedCallSite *cs : grp.sites) {
                        if (cs->any_arg_has_load) {
                            ef.has_data_dependent_gather = true;
                        }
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

                    stage_any_downsample |= ef.is_downsample;
                    stage_any_upsample |= ef.is_upsample;
                    stage_any_sep_x |= ef.is_separable_x;
                    stage_any_sep_y |= ef.is_separable_y;
                    if (wide_dims >= 2 || ef.has_data_dependent_gather ||
                        (wide_dims == 1 && !ef.is_separable_x && !ef.is_separable_y)) {
                        stage_any_2d_stencil = true;
                    }

                    if (grp.call_type == Call::Halide && grp.prod_idx >= 0) {
                        FuncNode &prod_node = dag.nodes[grp.prod_idx];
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

                int best_s1_dim = 0;
                int best_s1_votes = -1;
                for (size_t di = 0; di < stride1_votes.size(); ++di) {
                    if (stride1_votes[di] > best_s1_votes) {
                        best_s1_votes = stride1_votes[di];
                        best_s1_dim = static_cast<int>(di);
                    }
                }
                sa.preferred_stride1_dim = best_s1_dim;

                // Classify StageMotif.
                if (!sa.is_pure && sa.has_sequential_self_dep) {
                    sa.motif = StageMotif::SequentialRecurrence;
                } else if (!sa.is_pure && sa.has_scatter_store) {
                    sa.motif = StageMotif::HistogramScatter;
                } else if (!sa.is_pure && !sa.rvars.empty()) {
                    if (detect_matrix_multiply(sa, def, f_args)) {
                        sa.motif = StageMotif::MatrixMultiply;
                    } else {
                        int64_t rdom_total = 1;
                        for (const DimBound &rv : sa.rvars) {
                            rdom_total = saturating_mul_i64(rdom_total, std::max<int64_t>(1, rv.extent_est));
                        }
                        sa.motif = (rdom_total > 32) ? StageMotif::LargeReduction : StageMotif::SmallReduction;
                    }
                } else if (stage_any_downsample && !stage_any_upsample) {
                    sa.motif = StageMotif::Downsample;
                } else if (stage_any_upsample) {
                    sa.motif = StageMotif::Upsample;
                } else if (!stage_any_2d_stencil && (stage_any_sep_x != stage_any_sep_y)) {
                    sa.motif = StageMotif::SeparableStencil;
                } else if (stage_any_2d_stencil || (stage_any_sep_x && stage_any_sep_y)) {
                    sa.motif = StageMotif::Stencil;
                } else {
                    sa.motif = StageMotif::Pointwise;
                }

                node.stages.push_back(std::move(sa));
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
        node.pyramid_octave = std::max(node_octaves_xy[i].first, node_octaves_xy[i].second);
        dag.max_pyramid_depth = std::max(dag.max_pyramid_depth, node.pyramid_octave);
    }

    // Mark Structural Cut Points.
    const int64_t half_l2_bytes = static_cast<int64_t>(hw.cache_hierarchy.l2_bytes_per_core / 2);

    auto primary_motif = [](const FuncNode &n) -> StageMotif {
        if (n.stages.empty()) {
            return StageMotif::Pointwise;
        }
        return n.stages.back().motif;
    };

    for (int i = 0; i < num_nodes; ++i) {
        FuncNode &node = dag.nodes[i];
        auto mark_cut = [&](const std::string &reason) {
            if (!node.is_structural_cut) {
                node.is_structural_cut = true;
                node.cut_reason = reason;
            }
        };

        if (node.is_output) {
            mark_cut("pipeline_output");
        }
        if (node.is_extern) {
            mark_cut("extern_stage");
        }
        for (const StageAnalysis &sa : node.stages) {
            if (sa.motif == StageMotif::HistogramScatter) {
                mark_cut("histogram_scatter");
            } else if (sa.motif == StageMotif::SequentialRecurrence && sa.pure_dims.empty()) {
                mark_cut("sequential_recurrence");
            }
        }

        // Inspect outgoing edges to consumers.
        bool has_gather_consumer = false;
        bool has_downsample_octave_change = false;
        bool has_upsample_octave_change = false;
        for (const std::string &cname : node.consumers) {
            const FuncNode *cnode = dag.find_node(cname);
            if (!cnode) {
                continue;
            }
            for (const EdgeFootprint &ef : cnode->incoming_edges) {
                if (ef.producer_name != node.name) {
                    continue;
                }
                if (ef.has_data_dependent_gather) {
                    has_gather_consumer = true;
                }
                if (cnode->pyramid_octave != node.pyramid_octave) {
                    if (ef.is_downsample) {
                        has_downsample_octave_change = true;
                    }
                    if (ef.is_upsample) {
                        has_upsample_octave_change = true;
                    }
                }
            }
        }

        if (has_gather_consumer) {
            mark_cut("data_dependent_gather");
        }

        // Multi-scale pyramids (`max_pyramid_depth >= 3`, e.g., 8-level Laplacian/Gaussian
        // pyramids; NOT 1-level 2x2 Bayer CFA): materialize multi-consumer downsample pyramid
        // levels that fit within L3 cache, while leaving >L3 base volumes inline and single-consumer
        // upsample chains free to fuse via sliding windows into output strips (`HalideSchedulingGuide` §5.3).
        const int64_t l3_cap_bytes = static_cast<int64_t>(
            hw.cache_hierarchy.slc_or_l3_bytes > 0 ? hw.cache_hierarchy.slc_or_l3_bytes : (32ULL << 20));
        if (dag.max_pyramid_depth >= tuning.dag.multiscale_min_pyramid_depth) {
            if (has_downsample_octave_change &&
                node.consumers.size() >= 2 &&
                node.estimated_root_bytes >= tuning.dag.multiscale_min_cut_bytes &&
                node.estimated_root_bytes <= l3_cap_bytes) {
                mark_cut("multiscale_boundary");
            }
        }

        // Precompute tiny invariant LUT/matrix/scalar tables once at root (e.g. 4x3 color matrix).
        if (!node.is_output && !node.is_extern && !node.consumers.empty() &&
            node.estimated_root_points <= tuning.dag.tiny_invariant_table_max_points &&
            node.func.dimensions() <= 2 &&
            !node.stages.empty() && node.stages[0].ops.total_alu_ops() >= 3) {
            bool any_consumer_much_larger = false;
            for (const std::string &cname : node.consumers) {
                if (const FuncNode *cnode = dag.find_node(cname)) {
                    if (cnode->estimated_root_points >= 16 * std::max<int64_t>(1, node.estimated_root_points)) {
                        any_consumer_much_larger = true;
                        break;
                    }
                }
            }
            if (any_consumer_much_larger) {
                mark_cut("tiny_invariant_table");
            }
        }

        // On very large graphs (e.g., ResNet-50), partition at large L2-exceeding
        // multi-consumer or large-reduction boundaries to keep per-subgraph search linear.
        if (num_nodes > tuning.dag.large_dag_node_threshold) {
            bool has_large_red = false;
            for (const StageAnalysis &sa : node.stages) {
                if (sa.motif == StageMotif::LargeReduction || sa.motif == StageMotif::MatrixMultiply) {
                    has_large_red = true;
                }
            }
            if (has_large_red || (node.consumers.size() >= 2 && node.estimated_root_bytes > half_l2_bytes)) {
                mark_cut("large_dag_partition");
            }
        }
    }

    // Reverse-topological pass: group connected non-cut producers into their unique consumer cut's
    // Subgraph. Cheap pure inlinable helpers shared across subgraphs stay non-cut so RuleGenerator
    // can inline them instead of materializing full-frame DRAM buffers.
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
            if (node.func.can_be_inlined() && ops <= tuning.dag.shared_helper_inline_max_ops) {
                owner_cut[i] = *consumer_cuts.rbegin();
            } else {
                node.is_structural_cut = true;
                node.cut_reason = "shared_across_subgraphs";
                owner_cut[i] = i;
            }
        }
    }

    // Build Subgraphs in topological order of their sink cut index.
    std::map<int, int> cut_to_subgraph;
    for (int i = 0; i < num_nodes; ++i) {
        int cut_idx = owner_cut[i];
        if (cut_to_subgraph.find(cut_idx) == cut_to_subgraph.end()) {
            int sg_id = static_cast<int>(dag.subgraphs.size());
            cut_to_subgraph[cut_idx] = sg_id;
            Subgraph sg;
            sg.id = sg_id;
            dag.subgraphs.push_back(std::move(sg));
        }
    }

    for (int i = 0; i < num_nodes; ++i) {
        int sg_id = cut_to_subgraph[owner_cut[i]];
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

    aslog(1) << "ProfileGuided: DAG analyzed (" << dag.nodes.size() << " funcs, "
             << dag.subgraphs.size() << " subgraphs, max_pyramid_depth="
             << dag.max_pyramid_depth << ")\n";

    return dag;
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
