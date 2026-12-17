#include "schedule/Guards.h"

#include "analysis/Dataflow.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

bool is_well_formed_legacy_guard(const ParamGuardSpec &pg) {
    if (pg.param_name.empty()) {
        return false;
    }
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

GuardAtom convert_param_guard_to_atom(const ParamGuardSpec &pg) {
    switch (pg.kind) {
    case ParamGuardKind::ScalarEq:
        return GuardAtom{GuardKind::ScalarEq, pg.param_name, 0, 0, pg.value, false};
    case ParamGuardKind::BufferDimEq:
        return GuardAtom{GuardKind::DimEq, pg.param_name, pg.dim_index, pg.min_val, pg.value, false};
    case ParamGuardKind::BufferStrideEq:
        return GuardAtom{GuardKind::StrideEq, pg.param_name, pg.dim_index, 0, pg.value, false};
    case ParamGuardKind::BufferModulus:
        return GuardAtom{GuardKind::DimModulus, pg.param_name, pg.dim_index, 0, pg.value, false};
    }
    return GuardAtom{};
}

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

Expr evaluate_single_guard_atom(const GuardAtom &atom,
                                const std::map<std::string, Parameter> &param_by_name,
                                const std::vector<OutputImageParam> &out_bufs,
                                bool has_override) {
    switch (atom.kind) {
    case GuardKind::ScalarEq:
    case GuardKind::ScalarLe: {
        if (atom.param_name.empty()) {
            return Expr();
        }
        auto pit = param_by_name.find(atom.param_name);
        if (pit == param_by_name.end() || pit->second.is_buffer()) {
            return Expr();
        }
        const Parameter &p = pit->second;
        if (!p.type().is_int() && !p.type().is_uint()) {
            return Expr();
        }
        Expr pv = Variable::make(p.type(), p.name(), p);
        Expr rhs = p.type().is_uint() ?
                       Expr(UIntImm::make(p.type(), static_cast<uint64_t>(atom.value))) :
                       Expr(IntImm::make(p.type(), atom.value));
        return (atom.kind == GuardKind::ScalarEq) ? (pv == rhs) : (pv <= rhs);
    }

    case GuardKind::DimEq:
    case GuardKind::DimAtLeast:
    case GuardKind::DimModulus:
    case GuardKind::StrideEq: {
        if (atom.dim_index < 0) {
            return Expr();
        }
        Expr d_min, d_ext, d_str;
        if (atom.param_name.empty()) {
            if (out_bufs.empty() || atom.dim_index >= out_bufs[0].dimensions()) {
                return Expr();
            }
            d_min = out_bufs[0].dim(atom.dim_index).min();
            d_ext = out_bufs[0].dim(atom.dim_index).extent();
            d_str = out_bufs[0].dim(atom.dim_index).stride();
        } else {
            auto pit = param_by_name.find(atom.param_name);
            if (pit == param_by_name.end() || !pit->second.is_buffer() ||
                atom.dim_index >= pit->second.dimensions()) {
                return Expr();
            }
            const Parameter &p = pit->second;
            if (!has_override) {
                if (atom.kind == GuardKind::DimEq &&
                    (p.min_constraint(atom.dim_index).defined() ||
                     p.extent_constraint(atom.dim_index).defined())) {
                    return Expr();
                }
                if ((atom.kind == GuardKind::DimAtLeast || atom.kind == GuardKind::DimModulus) &&
                    p.extent_constraint(atom.dim_index).defined()) {
                    return Expr();
                }
                if (atom.kind == GuardKind::StrideEq &&
                    p.stride_constraint(atom.dim_index).defined()) {
                    return Expr();
                }
            }
            const std::string ds = std::to_string(atom.dim_index);
            d_min = Variable::make(Int(32), p.name() + ".min." + ds, p);
            d_ext = Variable::make(Int(32), p.name() + ".extent." + ds, p);
            d_str = Variable::make(Int(32), p.name() + ".stride." + ds, p);
        }

        switch (atom.kind) {
        case GuardKind::DimEq:
            if (atom.value <= 0) {
                return Expr();
            }
            return (d_min == static_cast<int>(atom.min_val)) &&
                   (d_ext == static_cast<int>(atom.value));
        case GuardKind::DimAtLeast:
            if (atom.value < 1) {
                return Expr();
            }
            return d_ext >= static_cast<int>(atom.value);
        case GuardKind::DimModulus: {
            if (atom.value < 2) {
                return Expr();
            }
            const int m = static_cast<int>(atom.value);
            const Expr ext_ok = (d_ext >= m) && ((d_ext / m) * m == d_ext);
            const bool need_min_mod =
                atom.check_min_modulus || (atom.param_name.empty() && atom.min_val != 0);
            return need_min_mod ? (((d_min / m) * m == d_min) && ext_ok) : ext_ok;
        }
        case GuardKind::StrideEq:
            return d_str == static_cast<int>(atom.value);
        case GuardKind::ScalarEq:
        case GuardKind::ScalarLe:
            break;
        }
        break;
    }
    }
    return Expr();
}

}  // namespace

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

namespace {

StageScheduleSpec *find_pure_stage_spec(FuncScheduleSpec &fs) {
    for (StageScheduleSpec &st : fs.stages) {
        if (st.stage_index == 0) {
            return &st;
        }
    }
    return nullptr;
}

std::set<std::string> collect_anchored_vars_on_func(const ScheduleTree &tree,
                                                    const std::string &func_name) {
    std::set<std::string> anchored;
    if (func_name.empty()) {
        return anchored;
    }
    for (const FuncScheduleSpec &other : tree.funcs) {
        if (other.compute_at_func == func_name && !other.compute_at_var.empty()) {
            anchored.insert(other.compute_at_var);
        }
        if (other.store_at_func == func_name && !other.store_at_var.empty()) {
            anchored.insert(other.store_at_var);
        }
        if (other.compute_with_func == func_name && !other.compute_with_var.empty()) {
            anchored.insert(other.compute_with_var);
        }
        for (const StagingSpec &vn : other.stagings) {
            if (vn.effective_anchor_func() == func_name) {
                if (!vn.compute_at_var.empty()) {
                    anchored.insert(vn.compute_at_var);
                }
                if (!vn.store_at_var.empty()) {
                    anchored.insert(vn.store_at_var);
                }
            }
        }
    }
    return anchored;
}

int64_t compute_work_gated_min_units(size_t out_idx,
                                     const ScheduleTree &tree,
                                     const FuncGraphInfo &dag,
                                     const HardwareModel &hw_model) {
    constexpr int64_t kMinWorkFloor = 4096;
    constexpr int64_t kMinWorkCeil = 262144;

    const FuncNode &node = dag.nodes[out_idx];
    int64_t ops_per_pt = (std::max)(int64_t{1}, total_node_alu_ops(node));
    for (size_t j = 0; j < dag.nodes.size() && j < tree.funcs.size(); ++j) {
        if (j == out_idx || dag.nodes[j].is_extern ||
            dag.nodes[j].subgraph_id != node.subgraph_id) {
            continue;
        }
        if (tree.funcs[j].placement != PlacementKind::ComputeRoot) {
            const int64_t add_ops = (std::max)(int64_t{0}, total_node_alu_ops(dag.nodes[j]));
            const int64_t max_i64 = (std::numeric_limits<int64_t>::max)();
            ops_per_pt = (ops_per_pt > max_i64 - add_ops) ? max_i64 : (ops_per_pt + add_ops);
        }
    }
    const int64_t io_mult =
        (node.producers.empty() && !dag.inferred_args.empty()) ?
            int64_t{2} :
            (1 + static_cast<int64_t>((std::min<size_t>)(2, node.producers.size())));
    const int64_t bytes_per_pt = (std::max)(int64_t{1}, saturating_mul_i64(static_cast<int64_t>(node.bytes_per_point), io_mult));
    const int eff_threads = (std::max)(1, hw_model.raw_profile.core_topology.effective_threads());

    int64_t lo = kMinWorkFloor;
    int64_t hi = kMinWorkCeil;
    while (lo < hi) {
        const int64_t mid = lo + (hi - lo) / 2;
        if (hw_model.costs.parallel_payoff_positive(
                eff_threads,
                saturating_mul_i64(mid, ops_per_pt),
                saturating_mul_i64(mid, bytes_per_pt))) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return std::clamp<int64_t>(lo, kMinWorkFloor, kMinWorkCeil);
}

bool try_gate_stage_outer_parallel_split(StageScheduleSpec &st0,
                                         const FuncNode &node,
                                         int64_t min_work_units) {
    if (!st0.fuses.empty() || st0.splits.empty() || node.func.output_buffers().empty()) {
        return false;
    }
    const int out_dims = node.func.output_buffers()[0].dimensions();
    if (out_dims <= 0) {
        return false;
    }

    std::set<std::string> parallel_vars;
    std::set<std::string> vec_or_unroll_vars;
    for (const LoopBinding &lb : st0.bindings) {
        if (!lb.is_rvar && lb.annotation == LoopAnnotation::Parallel) {
            parallel_vars.insert(lb.var);
        } else if (lb.annotation == LoopAnnotation::Vectorize ||
                   lb.annotation == LoopAnnotation::Unroll) {
            vec_or_unroll_vars.insert(lb.var);
        }
    }
    if (parallel_vars.empty()) {
        return false;
    }

    std::set<std::string> split_old_vars;
    for (const SplitDirective &sp : st0.splits) {
        split_old_vars.insert(sp.old_var);
    }

    std::map<std::string, int> pure_dim_origin;
    const size_t n_dim = (std::min)(node.pure_args.size(), static_cast<size_t>(out_dims));
    for (size_t d = 0; d < n_dim; ++d) {
        pure_dim_origin[node.pure_args[d]] = static_cast<int>(d);
    }

    for (SplitDirective &sp : st0.splits) {
        if (sp.is_rvar || sp.factor < 2) {
            continue;
        }
        auto oit = pure_dim_origin.find(sp.old_var);
        if (oit == pure_dim_origin.end()) {
            continue;
        }
        const int dim_idx = oit->second;
        if (parallel_vars.count(sp.outer_var) > 0 &&
            split_old_vars.count(sp.outer_var) == 0 &&
            vec_or_unroll_vars.count(sp.inner_var) == 0) {
            sp.symbolic_kind = SymbolicSplitKind::WorkGatedParallel;
            sp.min_work_units = min_work_units;
            sp.target_tasks = 0;
            if (sp.tail == TailStrategy::ShiftInwards) {
                sp.tail = TailStrategy::GuardWithIf;
            }
            return true;
        }
        pure_dim_origin.erase(sp.inner_var);
        if (sp.symbolic_kind == SymbolicSplitKind::Constant) {
            pure_dim_origin[sp.outer_var] = dim_idx;
        } else {
            pure_dim_origin.erase(sp.outer_var);
        }
    }
    return false;
}

std::vector<GuardAtom> collect_valid_legacy_atoms(
    const FuncScheduleSpec &spec,
    const FuncNode &node,
    const std::map<std::string, Parameter> &param_by_name) {
    std::vector<GuardAtom> raw;
    for (const ParamGuardSpec &pg : spec.param_guards) {
        if (is_well_formed_legacy_guard(pg)) {
            raw.push_back(convert_param_guard_to_atom(pg));
        }
    }
    for (const DimSpecializationSpec &ds : spec.specializations) {
        if (ds.dim_index < 0) {
            continue;
        }
        if (ds.modulus_val >= 2) {
            raw.push_back(
                GuardAtom{GuardKind::DimModulus, "", ds.dim_index, ds.min_val, ds.modulus_val, true});
        } else if (ds.extent_val > 0) {
            raw.push_back(
                GuardAtom{GuardKind::DimEq, "", ds.dim_index, ds.min_val, ds.extent_val, false});
        }
    }
    if (raw.empty() || !node.func.get_contents().defined()) {
        return {};
    }
    const std::vector<OutputImageParam> out_bufs = Func(node.func).output_buffers();
    std::vector<GuardAtom> valid;
    for (const GuardAtom &a : raw) {
        if (evaluate_single_guard_atom(a, param_by_name, out_bufs, /*has_override=*/false).defined()) {
            valid.push_back(a);
        }
    }
    return valid;
}

// Identifies the pure dim-0 split whose `tail` controls inner SIMD vectorization (`shift_idx_out`)
// and its inner vector width (`vec_lanes_out`, `req_dim0_out`), accounting for two-level
// `(xo, xvec)` + `(xoi, xi)` unrolled-vector splits as well as direct `(xo, xi)` splits.
bool find_dim0_vector_split(const StageScheduleSpec &st0,
                            const FuncNode &node,
                            int *vec_split_idx_out,
                            int *shift_split_idx_out,
                            int *vec_lanes_out,
                            int *req_dim0_out) {
    if (node.pure_args.empty() || st0.splits.empty()) {
        return false;
    }
    std::set<std::string> vec_vars;
    std::set<std::string> unroll_vars;
    for (const LoopBinding &lb : st0.bindings) {
        if (!lb.is_rvar && lb.annotation == LoopAnnotation::Vectorize) {
            vec_vars.insert(lb.var);
        } else if (!lb.is_rvar && lb.annotation == LoopAnnotation::Unroll) {
            unroll_vars.insert(lb.var);
        }
    }

    std::set<std::string> dim0_vars{node.pure_args[0]};
    std::map<std::string, int> produced_inner_of;
    int vec_idx = -1;
    for (size_t k = 0; k < st0.splits.size(); ++k) {
        const SplitDirective &sp = st0.splits[k];
        if (sp.is_rvar || dim0_vars.count(sp.old_var) == 0) {
            continue;
        }
        dim0_vars.insert(sp.outer_var);
        if (sp.symbolic_kind == SymbolicSplitKind::Constant) {
            dim0_vars.insert(sp.inner_var);
            produced_inner_of[sp.inner_var] = static_cast<int>(k);
            if (sp.factor >= 2 && vec_vars.count(sp.inner_var) > 0) {
                vec_idx = static_cast<int>(k);
            }
        }
    }
    if (vec_idx < 0) {
        return false;
    }

    const SplitDirective &vsp = st0.splits[static_cast<size_t>(vec_idx)];
    int shift_idx = vec_idx;
    int req_dim0 = vsp.factor;
    if (unroll_vars.count(vsp.outer_var) > 0) {
        auto pit = produced_inner_of.find(vsp.old_var);
        if (pit != produced_inner_of.end()) {
            const SplitDirective &psp = st0.splits[static_cast<size_t>(pit->second)];
            if (psp.factor >= vsp.factor) {
                shift_idx = pit->second;
                req_dim0 = psp.factor;
            }
        }
    }

    *vec_split_idx_out = vec_idx;
    *shift_split_idx_out = shift_idx;
    *vec_lanes_out = vsp.factor;
    *req_dim0_out = req_dim0;
    return true;
}

// Normalizes split tails on a fallback vs. fast-path stage: fallback stages force `GuardWithIf`
// on all symbolic pure splits (safe down to 1-pixel widths), while fast-path stages set
// `ShiftInwards` on `shift_split_idx` (and any unrolled inner splits), recording per-dim
// `DimAtLeast` extents in `req_ext_per_dim`.
void normalize_stage_tails_for_envelope(StageScheduleSpec &st,
                                        const FuncNode &node,
                                        int shift_split_idx,
                                        bool is_fast_path,
                                        std::map<int, int64_t> *req_ext_per_dim = nullptr) {
    std::set<std::string> unroll_or_vec_vars;
    for (const LoopBinding &lb : st.bindings) {
        if (!lb.is_rvar &&
            (lb.annotation == LoopAnnotation::Vectorize || lb.annotation == LoopAnnotation::Unroll)) {
            unroll_or_vec_vars.insert(lb.var);
        }
    }

    std::map<std::string, int> var_to_dim;
    for (size_t d = 0; d < node.pure_args.size(); ++d) {
        var_to_dim[node.pure_args[d]] = static_cast<int>(d);
    }

    for (size_t k = 0; k < st.splits.size(); ++k) {
        SplitDirective &sp = st.splits[k];
        if (sp.is_rvar) {
            continue;
        }
        auto it = var_to_dim.find(sp.old_var);
        if (it == var_to_dim.end()) {
            continue;
        }
        const int d = it->second;
        var_to_dim[sp.outer_var] = d;
        var_to_dim[sp.inner_var] = d;

        const bool dim_const =
            (static_cast<size_t>(d) < node.root_bounds.size() &&
             node.root_bounds[static_cast<size_t>(d)].is_constant &&
             node.root_bounds[static_cast<size_t>(d)].extent_est >= sp.factor);
        if (!is_fast_path) {
            if (!dim_const && sp.tail == TailStrategy::ShiftInwards) {
                sp.tail = TailStrategy::GuardWithIf;
            }
            continue;
        }

        if (static_cast<int>(k) == shift_split_idx) {
            sp.tail = TailStrategy::ShiftInwards;
            if (req_ext_per_dim != nullptr) {
                (*req_ext_per_dim)[d] = (std::max)((*req_ext_per_dim)[d], static_cast<int64_t>(sp.factor));
            }
        } else if (sp.symbolic_kind != SymbolicSplitKind::Constant) {
            if (!dim_const && sp.tail == TailStrategy::ShiftInwards) {
                sp.tail = TailStrategy::GuardWithIf;
            }
        } else if (sp.tail == TailStrategy::ShiftInwards && !dim_const) {
            const int64_t dim_est =
                static_cast<size_t>(d) < node.root_bounds.size() ?
                    node.root_bounds[static_cast<size_t>(d)].extent_est :
                    0;
            if (dim_est > 0 && sp.factor > dim_est) {
                sp.tail = TailStrategy::GuardWithIf;
            } else if (req_ext_per_dim != nullptr) {
                (*req_ext_per_dim)[d] = (std::max)((*req_ext_per_dim)[d], static_cast<int64_t>(sp.factor));
            }
        }
    }
}

std::optional<int64_t> estimate_arg_dim_extent(const Argument &arg,
                                               const Parameter &param,
                                               int dim,
                                               int default_extent) {
    if (param.defined() && dim < param.dimensions()) {
        if (auto ce = as_const_int(simplify(param.extent_constraint(dim)))) {
            return *ce;
        }
        if (auto ee = as_const_int(simplify(param.extent_constraint_estimate(dim)))) {
            return *ee;
        }
    }
    const auto &b_ests = arg.argument_estimates.buffer_estimates;
    if (dim >= 0 && static_cast<size_t>(dim) < b_ests.size() && b_ests[static_cast<size_t>(dim)].extent.defined()) {
        if (auto ae = as_const_int(simplify(b_ests[static_cast<size_t>(dim)].extent))) {
            return *ae;
        }
    }
    return default_extent > 0 ? std::optional<int64_t>(default_extent) : std::nullopt;
}

std::optional<StageScheduleSpec> build_interleaved_hwc_stage(
    const StageScheduleSpec &planar_stage,
    const FuncNode &node,
    int64_t channels,
    int vec_lanes,
    int64_t min_work_units,
    const std::set<std::string> &anchored_vars,
    const TuningConfig &tuning) {
    if (node.pure_args.size() != 3 || vec_lanes < 2) {
        return std::nullopt;
    }
    const std::string &x_var = node.pure_args[0];
    const std::string &y_var = node.pure_args[1];
    const std::string &c_var = node.pure_args[2];
    if (anchored_vars.count(c_var) > 0) {
        return std::nullopt;
    }
    for (const SplitDirective &sp : planar_stage.splits) {
        if (sp.old_var == c_var || sp.outer_var == c_var || sp.inner_var == c_var) {
            return std::nullopt;
        }
    }
    for (const FuseDirective &fu : planar_stage.fuses) {
        if (anchored_vars.count(fu.fused_var) > 0) {
            return std::nullopt;
        }
    }

    // Collect y-derived splits, leaf vars, and whether outer parallelism was active on st0.
    std::set<std::string> x_vars{x_var};
    std::set<std::string> y_vars{y_var};
    std::vector<SplitDirective> y_splits;
    std::set<std::string> y_old_vars;
    for (const SplitDirective &sp : planar_stage.splits) {
        if (sp.is_rvar) {
            return std::nullopt;
        }
        if (x_vars.count(sp.old_var) > 0) {
            x_vars.insert(sp.outer_var);
            x_vars.insert(sp.inner_var);
        } else if (y_vars.count(sp.old_var) > 0) {
            y_vars.insert(sp.outer_var);
            y_vars.insert(sp.inner_var);
            y_old_vars.insert(sp.old_var);
            SplitDirective ysp = sp;
            if (ysp.tail == TailStrategy::ShiftInwards) {
                ysp.tail = TailStrategy::GuardWithIf;
            }
            y_splits.push_back(std::move(ysp));
        } else {
            return std::nullopt;
        }
    }

    bool any_x_anchored = false;
    for (const std::string &xv : x_vars) {
        if (anchored_vars.count(xv) > 0) {
            any_x_anchored = true;
            break;
        }
    }

    bool had_parallel = false;
    for (const LoopBinding &lb : planar_stage.bindings) {
        if (lb.annotation == LoopAnnotation::Parallel) {
            had_parallel = true;
            break;
        }
    }

    std::vector<std::string> y_leaf_order;
    for (const std::string &rv : planar_stage.reorder_vars) {
        if (y_vars.count(rv) > 0 && y_old_vars.count(rv) == 0) {
            y_leaf_order.push_back(rv);
        }
    }
    if (y_leaf_order.empty()) {
        if (y_splits.empty()) {
            y_leaf_order.push_back(y_var);
        } else {
            for (const SplitDirective &ysp : y_splits) {
                if (y_old_vars.count(ysp.inner_var) == 0) {
                    y_leaf_order.push_back(ysp.inner_var);
                }
                if (y_old_vars.count(ysp.outer_var) == 0) {
                    y_leaf_order.push_back(ysp.outer_var);
                }
            }
        }
    }
    const std::string y_outer_var = y_leaf_order.back();

    auto gate_y_outer = [&](std::vector<SplitDirective> &splits) {
        if (!had_parallel || min_work_units <= 0 ||
            !is_directive_allowed(tuning.grammar, ScheduleDirective::Split) ||
            !is_directive_allowed(tuning.grammar, ScheduleDirective::Parallel) ||
            node.root_bounds.size() < 2 || node.root_bounds[1].is_constant) {
            return;
        }
        for (SplitDirective &sp : splits) {
            if (!sp.is_rvar && sp.outer_var == y_outer_var && y_old_vars.count(sp.outer_var) == 0) {
                sp.symbolic_kind = SymbolicSplitKind::WorkGatedParallel;
                sp.min_work_units = min_work_units;
                sp.target_tasks = 0;
                break;
            }
        }
    };

    const int c_int = static_cast<int>(channels);
    const bool can_fuse_cx =
        is_pure_dim_decoupled(node, 2) &&
        !any_x_anchored &&
        c_int >= 2 &&
        (vec_lanes % c_int) == 0 &&
        (vec_lanes / c_int) >= 2 &&
        is_directive_allowed(tuning.grammar, ScheduleDirective::Split) &&
        is_directive_allowed(tuning.grammar, ScheduleDirective::Fuse) &&
        is_directive_allowed(tuning.grammar, ScheduleDirective::Reorder) &&
        is_directive_allowed(tuning.grammar, ScheduleDirective::Vectorize);

    if (can_fuse_cx) {
        std::set<std::string> used_vars = collect_all_func_var_names(node, nullptr);
        used_vars.insert(y_vars.begin(), y_vars.end());
        const std::string hwc_xo = make_unique_var("pg_hwc_xo", used_vars);
        const std::string hwc_xi = make_unique_var("pg_hwc_xi", used_vars);
        const std::string hwc_cxi = make_unique_var("pg_hwc_cxi", used_vars);
        const int x_sub = vec_lanes / c_int;

        StageScheduleSpec hwc;
        hwc.stage_index = 0;
        hwc.splits.push_back(
            SplitDirective{x_var, hwc_xo, hwc_xi, x_sub, TailStrategy::ShiftInwards, false});
        for (const SplitDirective &ysp : y_splits) {
            hwc.splits.push_back(ysp);
        }
        gate_y_outer(hwc.splits);

        // `Schedule.cpp` executes `splits` first, then `reorder` before `fuses` when `reorder_vars`
        // names pre-fuse vars (`c_var`, `hwc_xi`), producing contiguous unit-stride `C * x_sub` lanes.
        hwc.reorder_vars = {c_var, hwc_xi, hwc_xo};
        hwc.reorder_vars.insert(hwc.reorder_vars.end(), y_leaf_order.begin(), y_leaf_order.end());
        hwc.fuses.push_back(FuseDirective{c_var, hwc_xi, hwc_cxi});
        hwc.bindings.push_back(LoopBinding{hwc_cxi, LoopAnnotation::Vectorize, false});
        if (had_parallel && is_directive_allowed(tuning.grammar, ScheduleDirective::Parallel)) {
            hwc.bindings.push_back(LoopBinding{y_outer_var, LoopAnnotation::Parallel, false});
        }
        for (const PrefetchSpec &pf : planar_stage.prefetches) {
            if (y_vars.count(pf.at_var) > 0 && y_vars.count(pf.from_var) > 0 &&
                y_old_vars.count(pf.at_var) == 0 && y_old_vars.count(pf.from_var) == 0) {
                hwc.prefetches.push_back(pf);
            }
        }
        return hwc;
    }

    if (!is_directive_allowed(tuning.grammar, ScheduleDirective::Unroll) ||
        !is_directive_allowed(tuning.grammar, ScheduleDirective::Reorder)) {
        return std::nullopt;
    }

    StageScheduleSpec hwc = planar_stage;
    hwc.fuses.clear();
    std::set<std::string> x_old_vars;
    for (const SplitDirective &sp : hwc.splits) {
        if (x_vars.count(sp.old_var) > 0) {
            x_old_vars.insert(sp.old_var);
        }
    }

    std::vector<std::string> x_leaf_order;
    for (const std::string &rv : planar_stage.reorder_vars) {
        if (x_vars.count(rv) > 0 && x_old_vars.count(rv) == 0) {
            x_leaf_order.push_back(rv);
        }
    }
    if (x_leaf_order.empty()) {
        x_leaf_order.push_back(x_var);
    }

    hwc.reorder_vars.clear();
    hwc.reorder_vars.push_back(c_var);
    hwc.reorder_vars.insert(hwc.reorder_vars.end(), x_leaf_order.begin(), x_leaf_order.end());
    hwc.reorder_vars.insert(hwc.reorder_vars.end(), y_leaf_order.begin(), y_leaf_order.end());

    std::vector<LoopBinding> kept_bindings;
    bool par_bound = false;
    for (const LoopBinding &lb : planar_stage.bindings) {
        if (lb.var == c_var) {
            continue;
        }
        if (x_vars.count(lb.var) > 0 && x_old_vars.count(lb.var) == 0) {
            kept_bindings.push_back(lb);
        } else if (y_vars.count(lb.var) > 0 && y_old_vars.count(lb.var) == 0) {
            if (lb.annotation == LoopAnnotation::Parallel) {
                par_bound = true;
            }
            kept_bindings.push_back(lb);
        }
    }
    kept_bindings.push_back(LoopBinding{c_var, LoopAnnotation::Unroll, false});
    if (had_parallel && !par_bound &&
        is_directive_allowed(tuning.grammar, ScheduleDirective::Parallel)) {
        kept_bindings.push_back(LoopBinding{y_outer_var, LoopAnnotation::Parallel, false});
    }
    hwc.bindings = std::move(kept_bindings);
    gate_y_outer(hwc.splits);
    return hwc;
}

}  // namespace

void synthesize_polymorphic_envelope(ScheduleTree &tree,
                                     const FuncGraphInfo &dag,
                                     const Target &target,
                                     const HardwareModel &hw_model,
                                     const TuningConfig &tuning) {
    synthesize_fast_path_guards(tree, dag, tuning.grammar);
    if (!tuning.grammar.enable_polymorphic_envelopes || tree.funcs.empty() || dag.nodes.empty() ||
        dag.subgraphs.size() > 3 || hw_model.caps.is_gpu || target.has_gpu_feature()) {
        return;
    }

    const size_t n_funcs = (std::min)(tree.funcs.size(), dag.nodes.size());
    std::vector<int64_t> min_work_per_func(n_funcs, 0);
    for (size_t i = 0; i < n_funcs; ++i) {
        const FuncNode &node = dag.nodes[i];
        const FuncScheduleSpec &fs = tree.funcs[i];
        if (node.is_output && !node.is_extern && fs.placement == PlacementKind::ComputeRoot) {
            min_work_per_func[i] = compute_work_gated_min_units(i, tree, dag, hw_model);
        }
    }
    // Keep `compute_with` sibling outputs synchronized on one work threshold so their fused
    // outer loops always select identical tile extents at runtime.
    for (size_t i = 0; i < n_funcs; ++i) {
        const std::string &peer_name = tree.funcs[i].compute_with_func;
        if (peer_name.empty() || min_work_per_func[i] <= 0) {
            continue;
        }
        const FuncNode *peer_node = dag.find_node(peer_name);
        if (peer_node != nullptr && static_cast<size_t>(peer_node->topo_index) < n_funcs) {
            const size_t p_idx = static_cast<size_t>(peer_node->topo_index);
            if (min_work_per_func[p_idx] > 0) {
                const int64_t shared = (std::min)(min_work_per_func[i], min_work_per_func[p_idx]);
                min_work_per_func[i] = shared;
                min_work_per_func[p_idx] = shared;
            }
        }
    }

    if (is_directive_allowed(tuning.grammar, ScheduleDirective::Split) &&
        is_directive_allowed(tuning.grammar, ScheduleDirective::Parallel)) {
        for (size_t i = 0; i < n_funcs; ++i) {
            FuncScheduleSpec &fs = tree.funcs[i];
            const FuncNode &node = dag.nodes[i];
            if (!node.is_output || node.is_extern || fs.placement != PlacementKind::ComputeRoot ||
                fs.has_lock(ScheduleLock::Stages) || fs.has_lock(ScheduleLock::SplitFactors)) {
                continue;
            }
            bool symbolic_spatial = false;
            for (size_t d = 0; d < node.root_bounds.size() && d < 2; ++d) {
                if (!node.root_bounds[d].is_constant) {
                    symbolic_spatial = true;
                    break;
                }
            }
            StageScheduleSpec *st0 = symbolic_spatial ? find_pure_stage_spec(fs) : nullptr;
            if (st0 != nullptr) {
                try_gate_stage_outer_parallel_split(*st0, node, min_work_per_func[i]);
            }
        }
    }

    if (!is_directive_allowed(tuning.grammar, ScheduleDirective::Specialize)) {
        return;
    }
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (fs.async_producer) {
            return;
        }
    }

    std::vector<Function> out_fns;
    for (const FuncNode &fn : dag.nodes) {
        if (fn.is_output && fn.func.get_contents().defined()) {
            out_fns.push_back(fn.func);
        }
    }
    std::map<std::string, Parameter> param_by_name;
    if (!out_fns.empty()) {
        for (const InferredArgument &ia : infer_arguments(Stmt(), out_fns)) {
            if (ia.param.defined()) {
                param_by_name.emplace(ia.arg.name, ia.param);
            }
        }
    }

    std::set<std::string> compute_with_targets;
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (!fs.compute_with_func.empty()) {
            compute_with_targets.insert(fs.compute_with_func);
        }
    }

    for (size_t i = 0; i < n_funcs; ++i) {
        FuncScheduleSpec &fs = tree.funcs[i];
        const FuncNode &node = dag.nodes[i];
        if (!node.is_output || node.is_extern || node.has_user_specializations ||
            fs.placement != PlacementKind::ComputeRoot || fs.has_lock(ScheduleLock::Stages) ||
            !fs.compute_with_func.empty() || compute_with_targets.count(fs.func_name) > 0 ||
            !fs.stage_specializations.empty() || node.func.output_buffers().empty()) {
            continue;
        }
        StageScheduleSpec *st0 = find_pure_stage_spec(fs);
        if (st0 == nullptr) {
            continue;
        }

        int vec_sp_idx = -1;
        int shift_sp_idx = -1;
        int vec_lanes = 1;
        int req_dim0 = 1;
        const bool has_dim0_vec =
            find_dim0_vector_split(*st0, node, &vec_sp_idx, &shift_sp_idx, &vec_lanes, &req_dim0);

        const std::vector<GuardAtom> legacy_atoms =
            collect_valid_legacy_atoms(fs, node, param_by_name);

        // Case A: Unconstrained 3D `W x H x C` (`C` in `{2, 3, 4}`) planar vs. interleaved HWC.
        const Parameter &out_param = node.func.output_buffers()[0];
        const int64_t est_c = (node.root_bounds.size() == 3) ? node.root_bounds[2].extent_est : 0;
        const int64_t min_c = (node.root_bounds.size() == 3) ? node.root_bounds[2].min_est : 0;
        bool case_a_eligible =
            has_dim0_vec &&
            node.stages.size() == 1 &&
            node.num_tuple_elements == 1 &&
            node.root_bounds.size() == 3 &&
            node.pure_args.size() == 3 &&
            out_param.defined() &&
            out_param.dimensions() == 3 &&
            est_c >= 2 && est_c <= 4 &&
            !out_param.stride_constraint(0).defined() &&
            !out_param.stride_constraint(2).defined();

        std::vector<std::string> unconstrained_3d_inputs;
        if (case_a_eligible) {
            for (const Argument &arg : dag.inferred_args) {
                if (!arg.is_buffer() || arg.dimensions != 3) {
                    continue;
                }
                auto pit = param_by_name.find(arg.name);
                if (pit == param_by_name.end() || !pit->second.is_buffer() ||
                    pit->second.dimensions() != 3) {
                    continue;
                }
                const Parameter &in_p = pit->second;
                const auto in_c = estimate_arg_dim_extent(
                    arg, in_p, 2, tuning.func_graph.default_channel_extent);
                if (!in_c || *in_c != est_c) {
                    continue;
                }
                if (in_p.stride_constraint(0).defined() || in_p.stride_constraint(2).defined()) {
                    case_a_eligible = false;
                    break;
                }
                unconstrained_3d_inputs.push_back(arg.name);
            }
        }

        if (case_a_eligible) {
            StageScheduleSpec planar_stage = *st0;
            std::map<int, int64_t> req_planar_ext;
            req_planar_ext[0] = (std::max)(static_cast<int64_t>(vec_lanes), static_cast<int64_t>(req_dim0));
            normalize_stage_tails_for_envelope(
                planar_stage, node, shift_sp_idx, /*is_fast_path=*/true, &req_planar_ext);
            normalize_stage_tails_for_envelope(
                *st0, node, shift_sp_idx, /*is_fast_path=*/false, nullptr);

            StageSpecialization planar_spec;
            planar_spec.stage_index = 0;
            planar_spec.guards = legacy_atoms;
            planar_spec.guards.push_back(GuardAtom{GuardKind::StrideEq, "", 0, 0, 1});
            for (const std::string &in_name : unconstrained_3d_inputs) {
                planar_spec.guards.push_back(GuardAtom{GuardKind::StrideEq, in_name, 0, 0, 1});
            }
            for (const auto &[d, min_ext] : req_planar_ext) {
                if (min_ext >= 2) {
                    planar_spec.guards.push_back(GuardAtom{GuardKind::DimAtLeast, "", d, 0, min_ext});
                }
            }
            planar_spec.stage_override = planar_stage;
            fs.stage_specializations.push_back(std::move(planar_spec));

            const std::set<std::string> anchored_vars =
                collect_anchored_vars_on_func(tree, fs.func_name);
            if (std::optional<StageScheduleSpec> hwc_stage = build_interleaved_hwc_stage(
                    planar_stage, node, est_c, vec_lanes, min_work_per_func[i], anchored_vars, tuning)) {
                std::set<std::string> hwc_in_set(
                    unconstrained_3d_inputs.begin(), unconstrained_3d_inputs.end());
                StageSpecialization hwc_spec;
                hwc_spec.stage_index = 0;
                for (const GuardAtom &la : legacy_atoms) {
                    if (la.kind == GuardKind::StrideEq &&
                        (la.param_name.empty() || hwc_in_set.count(la.param_name) > 0)) {
                        continue;
                    }
                    hwc_spec.guards.push_back(la);
                }
                hwc_spec.guards.push_back(GuardAtom{GuardKind::StrideEq, "", 2, 0, 1});
                hwc_spec.guards.push_back(GuardAtom{GuardKind::StrideEq, "", 0, 0, est_c});
                hwc_spec.guards.push_back(GuardAtom{GuardKind::DimEq, "", 2, min_c, est_c});
                hwc_spec.guards.push_back(
                    GuardAtom{GuardKind::DimAtLeast, "", 0, 0, req_planar_ext[0]});
                for (const auto &[d, min_ext] : req_planar_ext) {
                    if (d >= 1 && min_ext >= 2) {
                        hwc_spec.guards.push_back(GuardAtom{GuardKind::DimAtLeast, "", d, 0, min_ext});
                    }
                }
                for (const std::string &in_name : unconstrained_3d_inputs) {
                    hwc_spec.guards.push_back(GuardAtom{GuardKind::StrideEq, in_name, 2, 0, 1});
                    hwc_spec.guards.push_back(GuardAtom{GuardKind::StrideEq, in_name, 0, 0, est_c});
                }
                hwc_spec.stage_override = std::move(*hwc_stage);
                fs.stage_specializations.push_back(std::move(hwc_spec));
            }

            fs.param_guards.clear();
            fs.specializations.clear();
            continue;
        }

        // Case B: Width-tiered `ShiftInwards` fast path on symbolic dim-0 CPU outputs.
        if (has_dim0_vec && !node.round_up_safe &&
            !node.root_bounds.empty() && !node.root_bounds[0].is_constant) {
            StageScheduleSpec fast_stage = *st0;
            std::map<int, int64_t> req_fast_ext;
            req_fast_ext[0] = (std::max)(static_cast<int64_t>(vec_lanes), static_cast<int64_t>(req_dim0));
            normalize_stage_tails_for_envelope(
                fast_stage, node, shift_sp_idx, /*is_fast_path=*/true, &req_fast_ext);
            normalize_stage_tails_for_envelope(
                *st0, node, shift_sp_idx, /*is_fast_path=*/false, nullptr);

            StageSpecialization width_spec;
            width_spec.stage_index = 0;
            width_spec.guards = legacy_atoms;
            for (const auto &[d, min_ext] : req_fast_ext) {
                if (min_ext >= 2) {
                    width_spec.guards.push_back(GuardAtom{GuardKind::DimAtLeast, "", d, 0, min_ext});
                }
            }
            width_spec.stage_override = std::move(fast_stage);
            fs.stage_specializations.push_back(std::move(width_spec));
            fs.param_guards.clear();
            fs.specializations.clear();
        }
    }
}

std::vector<StageSpecialization> collect_effective_stage_specializations(const FuncScheduleSpec &spec,
                                                                         bool is_output,
                                                                         bool is_extern) {
    if (is_extern || !spec.compute_with_func.empty() || spec.async_producer) {
        return {};
    }
    std::vector<StageSpecialization> result = spec.stage_specializations;
    if (is_output && (!spec.param_guards.empty() || !spec.specializations.empty())) {
        StageSpecialization legacy;
        legacy.stage_index = 0;
        for (const ParamGuardSpec &pg : spec.param_guards) {
            if (is_well_formed_legacy_guard(pg)) {
                legacy.guards.push_back(convert_param_guard_to_atom(pg));
            }
        }
        for (const DimSpecializationSpec &ds : spec.specializations) {
            if (ds.dim_index < 0) {
                continue;
            }
            if (ds.modulus_val >= 2) {
                legacy.guards.push_back(
                    GuardAtom{GuardKind::DimModulus, "", ds.dim_index, ds.min_val, ds.modulus_val, true});
            } else if (ds.extent_val > 0) {
                legacy.guards.push_back(
                    GuardAtom{GuardKind::DimEq, "", ds.dim_index, ds.min_val, ds.extent_val, false});
            }
        }
        if (!legacy.guards.empty()) {
            result.push_back(std::move(legacy));
        }
    }
    return result;
}

Expr evaluate_guard_atoms(const Pipeline &pipeline,
                          const Func &f,
                          const std::vector<GuardAtom> &atoms,
                          bool has_override,
                          std::vector<GuardAtom> *resolved_atoms_out) {
    if (resolved_atoms_out != nullptr) {
        resolved_atoms_out->clear();
    }
    if (atoms.empty()) {
        return Expr();
    }

    std::map<std::string, Parameter> param_by_name;
    const bool needs_params = std::any_of(atoms.begin(), atoms.end(),
                                          [](const GuardAtom &a) { return !a.param_name.empty(); });
    if (needs_params && pipeline.defined()) {
        std::vector<Function> out_fns;
        for (const Func &of : pipeline.outputs()) {
            out_fns.push_back(of.function());
        }
        const std::vector<InferredArgument> inf_args = infer_arguments(Stmt(), out_fns);
        for (const InferredArgument &ia : inf_args) {
            if (ia.param.defined()) {
                param_by_name.emplace(ia.arg.name, ia.param);
            }
        }
    }

    const std::vector<OutputImageParam> out_bufs = f.output_buffers();
    Expr conj_cond;
    for (const GuardAtom &atom : atoms) {
        Expr c = evaluate_single_guard_atom(atom, param_by_name, out_bufs, has_override);
        if (!c.defined()) {
            if (has_override) {
                if (resolved_atoms_out != nullptr) {
                    resolved_atoms_out->clear();
                }
                return Expr();
            }
            continue;
        }
        conj_cond = conj_cond.defined() ? (conj_cond && c) : c;
        if (resolved_atoms_out != nullptr) {
            resolved_atoms_out->push_back(atom);
        }
    }
    return conj_cond;
}

void apply_synthesized_guards_to_func(Pipeline &pipeline,
                                      Func &f,
                                      const FuncScheduleSpec &spec,
                                      bool is_output,
                                      int func_handle,
                                      ScheduleExecutionLog *exec_log,
                                      const std::set<int> *stages_with_user_specs) {
    const std::vector<StageSpecialization> all_specs =
        collect_effective_stage_specializations(spec, is_output, f.is_extern());
    if (all_specs.empty()) {
        return;
    }

    for (const StageSpecialization &sp : all_specs) {
        if (sp.stage_override.has_value()) {
            continue;
        }
        if (sp.stage_index < 0 ||
            (sp.stage_index == 0 && !f.function().has_pure_definition()) ||
            (sp.stage_index >= 1 && sp.stage_index - 1 >= f.num_update_definitions())) {
            continue;
        }
        if (stages_with_user_specs != nullptr) {
            if (stages_with_user_specs->count(sp.stage_index) > 0) {
                continue;
            }
        } else {
            const Definition &def =
                (sp.stage_index == 0) ? f.function().definition() : f.function().update(sp.stage_index - 1);
            if (def.defined() && !def.specializations().empty()) {
                continue;
            }
        }

        std::vector<GuardAtom> resolved_atoms;
        Expr cond = evaluate_guard_atoms(pipeline, f, sp.guards, /*has_override=*/false, &resolved_atoms);
        if (!cond.defined() || resolved_atoms.empty()) {
            continue;
        }
        Stage target_stage = (sp.stage_index == 0) ? Stage(f) : f.update(sp.stage_index - 1);
        target_stage.specialize(cond);
        if (exec_log != nullptr && func_handle >= 0) {
            RecordedScheduleOp op;
            op.pass = ScheduleOpPass::StageAndGuard;
            op.kind = ScheduleOpKind::Specialize;
            op.func_name = spec.func_name;
            op.target_handle = func_handle;
            op.stage_index = sp.stage_index;
            op.result_handle = -1;
            op.guard_atoms = std::move(resolved_atoms);
            op.op = "specialize";
            exec_log->push(std::move(op));
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
