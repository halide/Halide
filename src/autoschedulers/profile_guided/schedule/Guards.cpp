#include "schedule/Guards.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

std::string escape_cpp_str(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        if (ch == '\\') out += "\\\\";
        else if (ch == '"')
            out += "\\\"";
        else
            out.push_back(ch);
    }
    return out;
}

// Guards are applied (and emitted) only on non-extern outputs without `compute_with`.
bool has_applicable_guards(const FuncScheduleSpec &spec, bool is_output, bool is_extern) {
    return is_output && !is_extern && spec.compute_with_func.empty() &&
           (!spec.specializations.empty() || !spec.param_guards.empty());
}

// Checks that do not depend on the live parameter: buffer guards need a dimension, and a
// modulus guard needs a modulus of at least 2.
bool is_well_formed(const ParamGuardSpec &pg) {
    switch (pg.kind) {
    case ParamGuardKind::ScalarEq:
        return true;
    case ParamGuardKind::BufferModulus:
        return pg.dim_index >= 0 && pg.value >= 2;
    case ParamGuardKind::BufferDimEq:
    case ParamGuardKind::BufferStrideEq:
        return pg.dim_index >= 0;
    }
    return false;
}

}  // namespace

// Attaches semantics-preserving parity specializations (`min % P == 0 && extent % P == 0`)
// onto output Funcs whose subgraph contains modular phase branching (e.g. Bayer `x % 2, y % 2`
// demosaicing), enabling `SimplifySpecializations` to fold phase predicates on the fast path
// while preserving the general fallback for odd or arbitrary runtime dimensions.
void synthesize_phase_parity_specializations(ScheduleTree &tree,
                                             const FuncGraphInfo &dag,
                                             const GrammarConfig &gtune) {
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &fs = tree.funcs[i];
        const FuncNode &fn = dag.nodes[i];
        if (!fn.is_output || fn.is_extern || fn.has_user_specializations ||
            !fs.compute_with_func.empty()) {
            continue;
        }
        std::vector<int> sg_phase(fn.root_bounds.size(), 1);
        for (const FuncNode &n : dag.nodes) {
            if (n.subgraph_id != fn.subgraph_id) {
                continue;
            }
            for (size_t d = 0; d < n.phase_period_per_dim.size() && d < sg_phase.size() && d < 2; ++d) {
                const int p = n.phase_period_per_dim[d];
                if (p >= 2 && p <= gtune.max_register_tile_dim) {
                    sg_phase[d] = (std::max)(sg_phase[d], p);
                }
            }
        }
        for (size_t d = 0; d < fn.root_bounds.size() && d < 2; ++d) {
            const int p = sg_phase[d];
            const DimBound &db = fn.root_bounds[d];
            if (p < 2 || db.is_constant || db.extent_est < p ||
                (db.extent_est % p) != 0 || (db.min_est % p) != 0) {
                continue;
            }
            bool already = false;
            for (const DimSpecializationSpec &ds : fs.specializations) {
                if (ds.dim_index == static_cast<int>(d)) {
                    already = true;
                    break;
                }
            }
            if (!already) {
                fs.specializations.push_back(DimSpecializationSpec{static_cast<int>(d), 0, 0, p});
            }
        }
    }
}

void synthesize_fast_path_guards(ScheduleTree &tree,
                                 const FuncGraphInfo &dag,
                                 const GrammarConfig &gtune) {
    if (tree.funcs.empty() || dag.nodes.empty() || gtune.specialize_max_const_extent <= 0 ||
        !is_directive_allowed(gtune, ScheduleDirective::Specialize)) {
        return;
    }

    // Never attach `.specialize()` onto trees containing `.async()` producers or `compute_with`
    // peers where Halide's `AsyncProducers` / `FuseLoopLevel` passes disallow branched schedules.
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (fs.async_producer) {
            return;
        }
    }

    synthesize_phase_parity_specializations(tree, dag, gtune);

    const std::set<std::string> &hot_scalar_params = dag.structural_scalar_params;
    const std::set<std::pair<std::string, int>> &hot_buffer_dims = dag.structural_buffer_dims;

    std::vector<ParamGuardSpec> shared_param_guards;
    const size_t max_param_guards = static_cast<size_t>((std::max)(0, gtune.max_param_guards));

    for (const Argument &arg : dag.inferred_args) {
        if (shared_param_guards.size() >= max_param_guards) {
            break;
        }
        if (!arg.is_buffer()) {
            if (!gtune.specialize_estimate_equality || !hot_scalar_params.count(arg.name) ||
                !arg.argument_estimates.scalar_estimate.defined()) {
                continue;
            }
            if (auto sv = as_const_int(simplify(arg.argument_estimates.scalar_estimate))) {
                if (*sv >= 1 && *sv <= 128) {
                    shared_param_guards.push_back(
                        ParamGuardSpec{ParamGuardKind::ScalarEq, arg.name, 0, 0, *sv});
                }
            }
            continue;
        }

        const auto &b_ests = arg.argument_estimates.buffer_estimates;
        // Size-generalizing divisibility guards (`extent % 16 == 0`) are always eligible for
        // structural buffer dims. Exact estimate-equality guards (`extent <= 16`) and their
        // coupled `stride_1 == 1` guard are opt-in via `specialize_estimate_equality`.
        bool dim0_unit_guarded = false;
        for (size_t d = 0; d < b_ests.size() && shared_param_guards.size() < max_param_guards; ++d) {
            auto bm = b_ests[d].min.defined() ? as_const_int(simplify(b_ests[d].min)) : std::optional<int64_t>(0);
            auto be = b_ests[d].extent.defined() ? as_const_int(simplify(b_ests[d].extent)) : std::nullopt;
            if (!bm || !be || *be < 1) {
                continue;
            }
            // Guard the size-generalizing unit-multiplier fast path (`dim(0).extent == 1` +
            // `stride_1 == 1`) whenever `dim(0).extent` is a hot divisor/channel-multiplier,
            // collapsing `d / CM -> d` for all input shapes; general small-extent equality guards
            // remain opt-in via `specialize_estimate_equality`.
            const bool is_unit_dim0_divisor =
                (gtune.specialize_unit_dim0_divisor && d == 0 && *be == 1 && b_ests.size() >= 2 &&
                 hot_buffer_dims.count({arg.name, 0}) > 0);
            const bool is_hot_small =
                is_unit_dim0_divisor ||
                (gtune.specialize_estimate_equality && *be <= 16 &&
                 hot_buffer_dims.count({arg.name, static_cast<int>(d)}) > 0);
            if (is_hot_small) {
                // When `dim(0).extent` is a small channel-multiplier divisor (`<= 2`), guard the
                // unit-multiplier fast path (`extent == 1`) that collapses `d / CM -> d` and `stride_1 == 1`.
                const int64_t target_ext = (d == 0 && *be <= 2 && b_ests.size() == 4) ? int64_t{1} : *be;
                shared_param_guards.push_back(ParamGuardSpec{
                    ParamGuardKind::BufferDimEq, arg.name, static_cast<int>(d), *bm, target_ext});
                if (d == 0 && target_ext == 1) {
                    dim0_unit_guarded = true;
                }
            } else if (hot_buffer_dims.count({arg.name, static_cast<int>(d)}) > 0 &&
                       *be >= 16 && (*be % 16) == 0) {
                shared_param_guards.push_back(ParamGuardSpec{
                    ParamGuardKind::BufferModulus, arg.name, static_cast<int>(d), 0, 16});
            }
        }
        if (dim0_unit_guarded && b_ests.size() >= 2 &&
            shared_param_guards.size() < max_param_guards) {
            shared_param_guards.push_back(
                ParamGuardSpec{ParamGuardKind::BufferStrideEq, arg.name, 1, 0, 1});
        }
    }

    if (shared_param_guards.empty()) {
        return;
    }

    // Attach conjunctive parameter guards onto single-output root stage when codegen budget is light
    // (<= 2 subgraphs) so `Simplify` folds constants across the entire fused nest in one IfThenElse.
    if (dag.subgraphs.size() <= 2) {
        for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
            FuncScheduleSpec &fs = tree.funcs[i];
            const FuncNode &fn = dag.nodes[i];
            if (!fn.is_output || fn.is_extern || fn.has_user_specializations ||
                !fs.compute_with_func.empty()) {
                continue;
            }
            fs.param_guards = shared_param_guards;
        }
    }
}

void apply_synthesized_guards_to_func(Pipeline &pipeline,
                                      Func &f,
                                      const FuncScheduleSpec &spec,
                                      bool is_output) {
    if (!has_applicable_guards(spec, is_output, f.is_extern()) ||
        (f.function().has_pure_definition() && !f.function().definition().specializations().empty())) {
        return;
    }

    Expr conj_cond;
    auto append_cond = [&](const Expr &c) {
        if (!c.defined()) return;
        conj_cond = conj_cond.defined() ? (conj_cond && c) : c;
    };

    if (!spec.param_guards.empty()) {
        std::vector<Function> out_fns;
        for (const Func &of : pipeline.outputs()) {
            out_fns.push_back(of.function());
        }
        std::vector<InferredArgument> inf_args = infer_arguments(Stmt(), out_fns);
        std::map<std::string, Parameter> param_by_name;
        for (const InferredArgument &ia : inf_args) {
            if (ia.param.defined()) {
                param_by_name.emplace(ia.arg.name, ia.param);
            }
        }

        for (const ParamGuardSpec &pg : spec.param_guards) {
            auto pit = param_by_name.find(pg.param_name);
            if (!is_well_formed(pg) || pit == param_by_name.end()) {
                continue;
            }
            const Parameter &p = pit->second;
            switch (pg.kind) {
            case ParamGuardKind::ScalarEq: {
                if (!p.is_buffer() && (p.type().is_int() || p.type().is_uint())) {
                    Expr pv = Variable::make(p.type(), p.name(), p);
                    Expr rhs = p.type().is_uint() ?
                                   Expr(UIntImm::make(p.type(), static_cast<uint64_t>(pg.value))) :
                                   Expr(IntImm::make(p.type(), pg.value));
                    append_cond(pv == rhs);
                }
                break;
            }
            case ParamGuardKind::BufferDimEq: {
                if (p.is_buffer() && pg.dim_index < p.dimensions() &&
                    !p.min_constraint(pg.dim_index).defined() &&
                    !p.extent_constraint(pg.dim_index).defined()) {
                    const std::string ds = std::to_string(pg.dim_index);
                    Expr mv = Variable::make(Int(32), p.name() + ".min." + ds, p);
                    Expr ev = Variable::make(Int(32), p.name() + ".extent." + ds, p);
                    append_cond(mv == static_cast<int>(pg.min_val));
                    append_cond(ev == static_cast<int>(pg.value));
                }
                break;
            }
            case ParamGuardKind::BufferStrideEq: {
                if (p.is_buffer() && pg.dim_index < p.dimensions() &&
                    !p.stride_constraint(pg.dim_index).defined()) {
                    const std::string ds = std::to_string(pg.dim_index);
                    Expr sv = Variable::make(Int(32), p.name() + ".stride." + ds, p);
                    append_cond(sv == static_cast<int>(pg.value));
                }
                break;
            }
            case ParamGuardKind::BufferModulus: {
                if (p.is_buffer() && pg.dim_index < p.dimensions() &&
                    !p.extent_constraint(pg.dim_index).defined()) {
                    const std::string ds = std::to_string(pg.dim_index);
                    Expr ev = Variable::make(Int(32), p.name() + ".extent." + ds, p);
                    const int m = static_cast<int>(pg.value);
                    append_cond((ev >= m) && ((ev / m) * m == ev));
                }
                break;
            }
            }
        }
    }

    const std::vector<OutputImageParam> out_bufs = f.output_buffers();
    if (!out_bufs.empty()) {
        const int n_dims = out_bufs[0].dimensions();
        for (const DimSpecializationSpec &ds : spec.specializations) {
            if (ds.dim_index < 0 || ds.dim_index >= n_dims) {
                continue;
            }
            if (ds.modulus_val >= 2) {
                Expr mn = out_bufs[0].dim(ds.dim_index).min();
                Expr ext = out_bufs[0].dim(ds.dim_index).extent();
                append_cond(((mn / ds.modulus_val) * ds.modulus_val == mn) &&
                            (ext >= ds.modulus_val) &&
                            ((ext / ds.modulus_val) * ds.modulus_val == ext));
            } else if (ds.extent_val > 0) {
                append_cond(out_bufs[0].dim(ds.dim_index).min() == static_cast<int>(ds.min_val));
                append_cond(out_bufs[0].dim(ds.dim_index).extent() == static_cast<int>(ds.extent_val));
            }
        }
    }

    if (conj_cond.defined()) {
        f.specialize(conj_cond);
    }
}

void emit_synthesized_guards_cpp(const FuncScheduleSpec &spec,
                                 const std::string &fc,
                                 bool is_output,
                                 bool is_extern,
                                 std::ostringstream &body_out) {
    if (fc.empty() || !has_applicable_guards(spec, is_output, is_extern)) {
        return;
    }

    body_out << "{\n"
             << "    ::Halide::Expr pg_guard_cond;\n"
             << "    auto pg_add_cond = [&](const ::Halide::Expr &pg_c) {\n"
             << "        if (pg_c.defined()) {\n"
             << "            pg_guard_cond = pg_guard_cond.defined() ? (pg_guard_cond && pg_c) : pg_c;\n"
             << "        }\n"
             << "    };\n";

    if (!spec.param_guards.empty()) {
        body_out << "    std::vector<::Halide::Internal::Function> pg_out_fns;\n"
                 << "    for (const ::Halide::Func &pg_of : pipeline.outputs()) {\n"
                 << "        pg_out_fns.push_back(pg_of.function());\n"
                 << "    }\n"
                 << "    const auto pg_inf_args = ::Halide::Internal::infer_arguments(::Halide::Internal::Stmt(), pg_out_fns);\n"
                 << "    std::map<std::string, ::Halide::Internal::Parameter> pg_pmap;\n"
                 << "    for (const auto &pg_ia : pg_inf_args) {\n"
                 << "        if (pg_ia.param.defined()) { pg_pmap.emplace(pg_ia.arg.name, pg_ia.param); }\n"
                 << "    }\n";

        for (const ParamGuardSpec &pg : spec.param_guards) {
            if (!is_well_formed(pg)) {
                continue;
            }
            const std::string p_esc = escape_cpp_str(pg.param_name);
            body_out << "    if (auto pg_it = pg_pmap.find(\"" << p_esc << "\"); pg_it != pg_pmap.end()) {\n"
                     << "        const auto &pg_p = pg_it->second;\n";
            switch (pg.kind) {
            case ParamGuardKind::ScalarEq:
                body_out << "        if (!pg_p.is_buffer() && (pg_p.type().is_int() || pg_p.type().is_uint())) {\n"
                         << "            ::Halide::Expr pg_v = ::Halide::Internal::Variable::make(pg_p.type(), pg_p.name(), pg_p);\n"
                         << "            ::Halide::Expr pg_r = pg_p.type().is_uint() ?\n"
                         << "                ::Halide::Expr(::Halide::Internal::UIntImm::make(pg_p.type(), static_cast<uint64_t>(" << pg.value << "))) :\n"
                         << "                ::Halide::Expr(::Halide::Internal::IntImm::make(pg_p.type(), static_cast<int64_t>(" << pg.value << ")));\n"
                         << "            pg_add_cond(pg_v == pg_r);\n"
                         << "        }\n";
                break;
            case ParamGuardKind::BufferDimEq:
                body_out << "        if (pg_p.is_buffer() && " << pg.dim_index << " < pg_p.dimensions() &&\n"
                         << "            !pg_p.min_constraint(" << pg.dim_index << ").defined() &&\n"
                         << "            !pg_p.extent_constraint(" << pg.dim_index << ").defined()) {\n"
                         << "            ::Halide::Expr pg_mv = ::Halide::Internal::Variable::make(::Halide::Int(32), pg_p.name() + \".min." << pg.dim_index << "\", pg_p);\n"
                         << "            ::Halide::Expr pg_ev = ::Halide::Internal::Variable::make(::Halide::Int(32), pg_p.name() + \".extent." << pg.dim_index << "\", pg_p);\n"
                         << "            pg_add_cond(pg_mv == " << pg.min_val << ");\n"
                         << "            pg_add_cond(pg_ev == " << pg.value << ");\n"
                         << "        }\n";
                break;
            case ParamGuardKind::BufferStrideEq:
                body_out << "        if (pg_p.is_buffer() && " << pg.dim_index << " < pg_p.dimensions() &&\n"
                         << "            !pg_p.stride_constraint(" << pg.dim_index << ").defined()) {\n"
                         << "            ::Halide::Expr pg_sv = ::Halide::Internal::Variable::make(::Halide::Int(32), pg_p.name() + \".stride." << pg.dim_index << "\", pg_p);\n"
                         << "            pg_add_cond(pg_sv == " << pg.value << ");\n"
                         << "        }\n";
                break;
            case ParamGuardKind::BufferModulus:
                body_out << "        if (pg_p.is_buffer() && " << pg.dim_index << " < pg_p.dimensions() &&\n"
                         << "            !pg_p.extent_constraint(" << pg.dim_index << ").defined()) {\n"
                         << "            ::Halide::Expr pg_ev = ::Halide::Internal::Variable::make(::Halide::Int(32), pg_p.name() + \".extent." << pg.dim_index << "\", pg_p);\n"
                         << "            pg_add_cond((pg_ev >= " << pg.value << ") && ((pg_ev / " << pg.value << ") * " << pg.value << " == pg_ev));\n"
                         << "        }\n";
                break;
            }
            body_out << "    }\n";
        }
    }

    if (!spec.specializations.empty()) {
        body_out << "    const auto pg_obufs = " << fc << ".output_buffers();\n"
                 << "    if (!pg_obufs.empty()) {\n";
        for (const DimSpecializationSpec &ds : spec.specializations) {
            if (ds.dim_index < 0) continue;
            if (ds.modulus_val >= 2) {
                const std::string d_min = "pg_obufs[0].dim(" + std::to_string(ds.dim_index) + ").min()";
                const std::string d_ext = "pg_obufs[0].dim(" + std::to_string(ds.dim_index) + ").extent()";
                body_out << "        pg_add_cond(((" << d_min << " / " << ds.modulus_val << ") * "
                         << ds.modulus_val << " == " << d_min << ") && (" << d_ext << " >= "
                         << ds.modulus_val << ") && ((" << d_ext << " / " << ds.modulus_val
                         << ") * " << ds.modulus_val << " == " << d_ext << "));\n";
            } else if (ds.extent_val > 0) {
                body_out << "        pg_add_cond(pg_obufs[0].dim(" << ds.dim_index << ").min() == " << ds.min_val << ");\n"
                         << "        pg_add_cond(pg_obufs[0].dim(" << ds.dim_index << ").extent() == " << ds.extent_val << ");\n";
            }
        }
        body_out << "    }\n";
    }

    body_out << "    if (pg_guard_cond.defined()) {\n"
             << "        " << fc << ".specialize(pg_guard_cond);\n"
             << "    }\n"
             << "}\n";
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
