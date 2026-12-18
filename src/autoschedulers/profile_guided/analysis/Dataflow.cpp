#include "analysis/Dataflow.h"

#include "util/SaturatingMath.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

Type widest_output_type(const FuncNode &node) {
    if (node.output_types.empty()) {
        return Float(32);
    }
    Type best = node.output_types[0];
    for (size_t i = 1; i < node.output_types.size(); ++i) {
        if (node.output_types[i].bits() > best.bits()) {
            best = node.output_types[i];
        }
    }
    return best;
}

int natural_vector_lanes(const FuncNode &node, const HardwareProfile &hw) {
    return clamp_int(hw.simd.natural_lanes(widest_output_type(node)), 1, 64);
}

int effective_vector_lanes(int natural_v, int64_t dim_extent) {
    if (natural_v <= 1 || dim_extent <= 1) {
        return 1;
    }
    if (dim_extent >= natural_v) {
        return natural_v;
    }
    int v = natural_v;
    while (v > 2 && v > dim_extent) {
        v /= 2;
    }
    return v <= dim_extent ? v : 1;
}

bool is_extern_func(const FuncNode &node) {
    if (node.is_extern) {
        return true;
    }
    if (node.func.get_contents().defined() && node.func.has_extern_definition()) {
        return true;
    }
    return false;
}

bool can_inline_func(const FuncNode &node) {
    if (node.is_output || is_extern_func(node) || node.is_structural_cut) {
        return false;
    }
    if (node.can_be_inlined) {
        return true;
    }
    if (node.func.get_contents().defined()) {
        return node.func.can_be_inlined();
    }
    return node.stages.size() == 1 &&
           node.stages[0].is_pure &&
           node.stages[0].rvars.empty();
}

bool is_hard_semantic_cut_node(const FuncNode &node) {
    return node.is_output ||
           is_extern_func(node) ||
           node.pyramid_octave >= 1 ||
           node.cut_reason == CutReason::HostOnlyType ||
           node.cut_reason == CutReason::HistogramScatter ||
           node.cut_reason == CutReason::ScatterConsumerRoot ||
           node.cut_reason == CutReason::SequentialRecurrence ||
           node.cut_reason == CutReason::DataDependentGather;
}

bool is_pure_undef_stage(const FuncNode &node, int stage_index) {
    if (stage_index != 0) {
        return false;
    }
    if (node.is_pure_undef) {
        return true;
    }
    if (!node.func.get_contents().defined() || !node.func.has_pure_definition()) {
        return false;
    }
    const std::vector<Expr> &vals = node.func.values();
    if (vals.empty()) {
        return false;
    }
    for (const Expr &e : vals) {
        if (!e.defined() || !is_undef(e)) {
            return false;
        }
    }
    return true;
}

int num_func_stages(const FuncNode &node) {
    if (is_extern_func(node)) {
        return 0;
    }
    if (!node.stages.empty()) {
        return static_cast<int>(node.stages.size());
    }
    if (node.func.get_contents().defined()) {
        int n = node.func.has_pure_definition() ? 1 : 0;
        n += static_cast<int>(node.func.updates().size());
        return n;
    }
    return 0;
}

const StageAnalysis *find_stage_analysis(const FuncNode &node, int stage_index) {
    for (const StageAnalysis &s : node.stages) {
        if (s.stage_index == stage_index) {
            return &s;
        }
    }
    if (stage_index >= 0 && stage_index < static_cast<int>(node.stages.size())) {
        return &node.stages[stage_index];
    }
    return nullptr;
}

const FuncTraceSummary *find_trace_summary(const TraceReport *trace, const std::string &func_name) {
    if (!trace || !trace->trace_succeeded) {
        return nullptr;
    }
    auto it = trace->func_summaries.find(func_name);
    return it == trace->func_summaries.end() ? nullptr : &it->second;
}

std::vector<std::string> get_pure_storage_args(const FuncNode &node) {
    if (!node.pure_args.empty()) {
        return node.pure_args;
    }
    if (node.func.get_contents().defined() && !node.func.args().empty()) {
        return node.func.args();
    }
    std::vector<std::string> args;
    if (!node.root_bounds.empty()) {
        for (const DimBound &d : node.root_bounds) {
            if (!d.is_rvar && !d.var.empty()) {
                args.push_back(d.var);
            }
        }
        return args;
    }
    if (!node.stages.empty()) {
        for (const DimBound &d : node.stages[0].pure_dims) {
            if (!d.var.empty()) {
                args.push_back(d.var);
            }
        }
    }
    return args;
}

namespace {

// Returns the Halide IR `Definition` for `stage_index` (0 = pure stage, >= 1 = update),
// or nullptr if `node.func` is undefined or `stage_index` is out of range.
const Definition *find_stage_definition(const FuncNode &node, int stage_index) {
    if (!node.func.get_contents().defined()) {
        return nullptr;
    }
    if (stage_index == 0 && node.func.has_pure_definition()) {
        return &node.func.definition();
    }
    if (stage_index >= 1 && stage_index - 1 < static_cast<int>(node.func.updates().size())) {
        return &node.func.update(stage_index - 1);
    }
    return nullptr;
}

// Resolves a pure dimension's `DimBound` from stage analysis, root bounds, or trace extents.
DimBound lookup_pure_dim_bound(const FuncNode &node,
                               const StageAnalysis *sa,
                               const FuncTraceSummary *ts,
                               const std::string &var_name,
                               int fallback_pos) {
    if (sa != nullptr) {
        for (const DimBound &db : sa->pure_dims) {
            if (db.var == var_name) {
                return db;
            }
        }
    }
    for (size_t i = 0; i < node.root_bounds.size(); ++i) {
        if (node.root_bounds[i].var == var_name) {
            DimBound db = node.root_bounds[i];
            if (ts != nullptr && i < ts->observed_extent.size() &&
                ts->observed_extent[i] > 0 && db.extent_est <= 0) {
                db.extent_est = ts->observed_extent[i];
            }
            return db;
        }
    }
    DimBound db;
    db.var = var_name;
    db.extent_est = 64;
    if (ts != nullptr && fallback_pos >= 0 &&
        fallback_pos < static_cast<int>(ts->observed_extent.size()) &&
        ts->observed_extent[fallback_pos] > 0) {
        db.extent_est = ts->observed_extent[fallback_pos];
    }
    return db;
}

// Resolves an RVar's `DimBound` from stage analysis, falling back to extent 16 when absent.
DimBound lookup_rvar_dim_bound(const StageAnalysis *sa, const std::string &var_name) {
    if (sa != nullptr) {
        for (const DimBound &db : sa->rvars) {
            if (db.var == var_name) {
                return db;
            }
        }
    }
    DimBound db;
    db.var = var_name;
    db.extent_est = 16;
    db.is_rvar = true;
    return db;
}

}  // namespace

StageDimsInfo extract_stage_dims(const FuncNode &node, const TraceReport *trace, int stage_index) {
    StageDimsInfo info;
    const StageAnalysis *sa = find_stage_analysis(node, stage_index);
    const Definition *def = find_stage_definition(node, stage_index);
    if (def == nullptr) {
        if (sa != nullptr) {
            info.pure_dims = sa->pure_dims;
            for (DimBound &db : info.pure_dims) {
                db.is_rvar = false;
            }
            info.rvars = sa->rvars;
            for (DimBound &db : info.rvars) {
                db.is_rvar = true;
            }
        }
        return info;
    }

    const FuncTraceSummary *ts = find_trace_summary(trace, node.name);
    for (const ReductionVariable &rv : def->schedule().rvars()) {
        DimBound db = lookup_rvar_dim_bound(sa, rv.var);
        db.var = rv.var;
        db.is_rvar = true;
        std::optional<int64_t> cext = as_const_int(rv.extent);
        if (cext.has_value()) {
            db.is_constant = true;
            db.extent_est = (std::max)(int64_t{1}, *cext);
        } else {
            // Symbolic IR RVar extents cannot be unrolled or vectorized even if estimated constant.
            db.is_constant = false;
        }
        info.rvars.push_back(std::move(db));
    }

    const auto &f_args = node.func.args();
    int pure_idx = 0;
    if (stage_index == 0) {
        for (const std::string &arg_name : f_args) {
            DimBound db = lookup_pure_dim_bound(node, sa, ts, arg_name, pure_idx++);
            db.var = arg_name;
            db.is_rvar = false;
            db.is_constant = false;
            info.pure_dims.push_back(std::move(db));
        }
        return info;
    }

    const auto &upd_args = def->args();
    for (size_t ai = 0; ai < upd_args.size() && ai < f_args.size(); ++ai) {
        const Variable *v = upd_args[ai].as<Variable>();
        if (v == nullptr || v->param.defined() || v->reduction_domain.defined() ||
            v->name != f_args[ai]) {
            continue;
        }
        DimBound db = lookup_pure_dim_bound(node, sa, ts, v->name, pure_idx++);
        db.var = v->name;
        db.is_rvar = false;
        db.is_constant = false;
        info.pure_dims.push_back(std::move(db));
    }
    return info;
}

int64_t min_safe_extent_for_dim(const FuncNode &node,
                                const TraceReport *trace,
                                const DimBound &dim) {
    int64_t ext = dim.extent_est > 0 ? dim.extent_est : 1;
    const FuncTraceSummary *ts = find_trace_summary(trace, node.name);
    if (ts) {
        std::vector<std::string> args = get_pure_storage_args(node);
        for (size_t i = 0; i < args.size() && i < ts->observed_extent.size(); ++i) {
            if (args[i] == dim.var && ts->observed_extent[i] > 0) {
                ext = (std::min)(ext, ts->observed_extent[i]);
                break;
            }
        }
    }
    if (node.is_output && trace && !trace->proxy_output_extents.empty()) {
        std::vector<std::string> args = get_pure_storage_args(node);
        for (size_t i = 0; i < args.size() && i < trace->proxy_output_extents.size(); ++i) {
            if (args[i] == dim.var && trace->proxy_output_extents[i] > 0) {
                ext = (std::min)(ext, static_cast<int64_t>(trace->proxy_output_extents[i]));
                break;
            }
        }
    }
    return ext;
}

AssocCheckInfo check_update_associativity(const FuncNode &node, int stage_index) {
    AssocCheckInfo res;
    if (stage_index < 1) {
        return res;
    }
    const StageAnalysis *sa = find_stage_analysis(node, stage_index);
    if (sa && sa->has_sequential_self_dep) {
        return res;
    }

    const Definition *def = find_stage_definition(node, stage_index);
    if (def != nullptr && !def->values().empty()) {
        AssociativeOp op = prove_associativity(node.func.name(), def->args(), def->values());
        res.associative = op.associative();
        res.commutative = op.commutative();
        res.all_binary_self_update = !op.xs.empty();
        for (const auto &x_rep : op.xs) {
            if (x_rep.var.empty()) {
                res.all_binary_self_update = false;
                break;
            }
        }
        bool self_in_lhs = false;
        for (const Expr &arg : def->args()) {
            if (!arg.defined()) {
                continue;
            }
            visit_with(arg, [&](auto *self, const Call *call) {
                if (call->call_type == Call::Halide && call->name == node.func.name()) {
                    self_in_lhs = true;
                }
                self->visit_base(call);
            });
        }
        res.lhs_self_referential = self_in_lhs;
        return res;
    }

    if (sa && !sa->rvar_is_associative.empty()) {
        bool all_assoc = true;
        for (bool b : sa->rvar_is_associative) {
            all_assoc = all_assoc && b;
        }
        res.associative = all_assoc;
        res.commutative = all_assoc;
        res.all_binary_self_update = all_assoc;
    }
    return res;
}

std::set<std::string> collect_all_func_var_names(const FuncNode &node, const TraceReport *trace) {
    std::set<std::string> used;
    for (const std::string &a : get_pure_storage_args(node)) {
        used.insert(a);
    }
    int n_stages = num_func_stages(node);
    for (int s = 0; s < n_stages; ++s) {
        StageDimsInfo dims = extract_stage_dims(node, trace, s);
        for (const DimBound &d : dims.pure_dims) {
            used.insert(d.var);
        }
        for (const DimBound &d : dims.rvars) {
            used.insert(d.var);
        }
    }
    return used;
}

std::string make_unique_var(const std::string &base, std::set<std::string> &used) {
    std::string clean;
    clean.reserve(base.size());
    for (char ch : base) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '_') {
            clean.push_back(ch);
        } else {
            clean.push_back('_');
        }
    }
    if (clean.empty() || (clean[0] >= '0' && clean[0] <= '9')) {
        clean = "pg_" + clean;
    }
    if (used.find(clean) == used.end()) {
        used.insert(clean);
        return clean;
    }
    for (int idx = 1;; ++idx) {
        std::string cand = clean + "_" + std::to_string(idx);
        if (used.find(cand) == used.end()) {
            used.insert(cand);
            return cand;
        }
    }
}

int64_t total_node_alu_ops(const FuncNode &node) {
    int64_t total = 0;
    for (const StageAnalysis &s : node.stages) {
        total += s.ops.total_alu_ops() + s.ops.loads;
    }
    return total;
}

int64_t total_node_work_ops(const FuncNode &node) {
    int64_t total = 0;
    for (const StageAnalysis &s : node.stages) {
        int64_t pts = 1;
        if (!s.pure_dims.empty()) {
            for (const DimBound &d : s.pure_dims) {
                pts = (std::min)(int64_t{1} << 40, pts * (std::max)(int64_t{1}, d.extent_est));
            }
        } else {
            pts = (std::max)(int64_t{1}, node.estimated_root_points);
        }
        for (const DimBound &r : s.rvars) {
            pts = (std::min)(int64_t{1} << 40, pts * (std::max)(int64_t{1}, r.extent_est));
        }
        const int64_t ops = (std::max)(int64_t{1}, s.ops.total_alu_ops() + s.ops.loads);
        total = (std::min)(int64_t{1} << 40, total + pts * ops);
    }
    return (std::max)(total, node.estimated_root_points);
}

namespace {

FuncId resolve_node_id(const FuncGraphInfo &dag, const FuncNode &node) {
    if (const FuncNode *cand = dag.node_at(node.topo_index);
        cand == &node || (cand != nullptr && !node.name.empty() && cand->name == node.name)) {
        return static_cast<FuncId>(node.topo_index);
    }
    return dag.find_node_index(node.name);
}

bool edge_matches_producer(const EdgeFootprint &edge, FuncId prod_id, const std::string &prod_name) {
    if (edge.producer_idx != kInvalidFuncId && prod_id != kInvalidFuncId) {
        return edge.producer_idx == prod_id;
    }
    return !prod_name.empty() && edge.producer_name == prod_name;
}

const FuncNode *sole_producer_node(const FuncGraphInfo &dag, const FuncNode &node) {
    if (node.producer_indices.size() == 1 &&
        (node.producers.empty() || node.producers.size() == 1)) {
        return dag.node_at(node.producer_indices[0]);
    }
    if (node.producers.size() == 1) {
        return dag.find_node(node.producers[0]);
    }
    return nullptr;
}

}  // namespace

bool is_pure_input_boundary_wrapper(const FuncGraphInfo &dag,
                                    const FuncNode &node,
                                    int64_t alu_ops,
                                    int max_ops) {
    if (!can_inline_func(node) || alu_ops > max_ops || node.stages.size() != 1) {
        return false;
    }
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (ef.is_downsample || ef.is_upsample) {
            return false;
        }
        for (size_t d = 0; d < ef.stencil_span_per_dim.size() && d < 2; ++d) {
            if (ef.stencil_span_per_dim[d] > 1) {
                return false;
            }
        }
    }
    const bool has_producers = !node.producer_indices.empty() || !node.producers.empty();
    if (!has_producers && node.estimated_root_points > 256) {
        return true;
    }
    // Derived boundary wrappers (e.g. `BoundaryConditions::repeat_edge` or `select(in_bounds,
    // input(...), 0)`) contain only index clamping/predicates (`Min`/`Max`/`Select`/`Cast`) and no
    // floating-point or multiplicative pixel math (`Mul`/`Div`), unlike color conversions (`gray`).
    if (has_producers && node.func.get_contents().defined() && node.func.has_pure_definition()) {
        bool has_pixel_math = false;
        for (const Expr &val : node.func.definition().values()) {
            if (!val.defined()) {
                continue;
            }
            visit_with(
                val,
                [&](auto *, const Mul *) {
                    has_pixel_math = true;
                },
                [&](auto *, const Div *) {
                    has_pixel_math = true;
                },
                [&](auto *self, const Add *op) {
                    if (op->type.is_float()) {
                        has_pixel_math = true;
                        return;
                    }
                    self->visit_base(op);
                });
            if (has_pixel_math) {
                return false;
            }
        }
    }
    const FuncNode *cur = &node;
    int64_t chain_ops = alu_ops;
    for (int hop = 0; hop < 4; ++hop) {
        const FuncNode *p = sole_producer_node(dag, *cur);
        if (!p || !can_inline_func(*p)) {
            return false;
        }
        chain_ops += total_node_alu_ops(*p);
        if (chain_ops > max_ops) {
            return false;
        }
        if (p->producer_indices.empty() && p->producers.empty()) {
            return true;
        }
        cur = p;
    }
    return false;
}

bool all_outgoing_edges_pointwise(const FuncGraphInfo &dag, const FuncNode &producer) {
    const FuncId prod_id = resolve_node_id(dag, producer);
    bool all_pw = true;
    detail::for_each_direct_consumer_id(dag, producer, [&](FuncId cid) {
        if (!all_pw) {
            return;
        }
        const FuncNode *cnode = dag.node_at(cid);
        if (!cnode) {
            return;
        }
        for (const EdgeFootprint &edge : cnode->incoming_edges) {
            if (edge_matches_producer(edge, prod_id, producer.name)) {
                if (!edge.is_pointwise || edge.has_data_dependent_gather ||
                    edge.is_downsample || edge.is_upsample) {
                    all_pw = false;
                    return;
                }
            }
        }
    });
    return all_pw;
}

bool any_outgoing_edge_has_gather(const FuncGraphInfo &dag, const FuncNode &producer) {
    const FuncId prod_id = resolve_node_id(dag, producer);
    bool found = false;
    detail::for_each_direct_consumer_id(dag, producer, [&](FuncId cid) {
        if (found) {
            return;
        }
        const FuncNode *cnode = dag.node_at(cid);
        if (!cnode) {
            return;
        }
        for (const EdgeFootprint &edge : cnode->incoming_edges) {
            if (edge_matches_producer(edge, prod_id, producer.name) &&
                edge.has_data_dependent_gather) {
                found = true;
                return;
            }
        }
    });
    return found;
}

int64_t max_outgoing_stencil_span(const FuncGraphInfo &dag, const FuncNode &producer, int dim_index) {
    const FuncId prod_id = resolve_node_id(dag, producer);
    int64_t max_span = 1;
    detail::for_each_direct_consumer_id(dag, producer, [&](FuncId cid) {
        const FuncNode *cnode = dag.node_at(cid);
        if (!cnode) {
            return;
        }
        for (const EdgeFootprint &edge : cnode->incoming_edges) {
            if (edge_matches_producer(edge, prod_id, producer.name) &&
                dim_index >= 0 &&
                dim_index < static_cast<int>(edge.stencil_span_per_dim.size())) {
                max_span = (std::max)(max_span, edge.stencil_span_per_dim[dim_index]);
            }
        }
    });
    return max_span;
}

const Subgraph *resolve_subgraph(const FuncGraphInfo &dag, int subgraph_id, Subgraph *fallback_storage) {
    if (subgraph_id >= 0 && static_cast<size_t>(subgraph_id) < dag.subgraphs.size() &&
        dag.subgraphs[subgraph_id].id == subgraph_id) {
        return &dag.subgraphs[subgraph_id];
    }
    for (const auto &sg : dag.subgraphs) {
        if (sg.id == subgraph_id) {
            return &sg;
        }
    }
    if (subgraph_id >= 0 && static_cast<size_t>(subgraph_id) < dag.subgraphs.size()) {
        return &dag.subgraphs[subgraph_id];
    }
    if (dag.subgraphs.empty() && !dag.nodes.empty() && subgraph_id == 0 && fallback_storage != nullptr) {
        fallback_storage->id = 0;
        fallback_storage->func_indices.clear();
        fallback_storage->root_cut_func_indices.clear();
        fallback_storage->external_producer_indices.clear();
        for (size_t i = 0; i < dag.nodes.size(); ++i) {
            fallback_storage->func_indices.push_back(static_cast<int>(i));
            if (dag.nodes[i].is_output || dag.nodes[i].is_structural_cut) {
                fallback_storage->root_cut_func_indices.push_back(static_cast<int>(i));
            }
        }
        return fallback_storage;
    }
    return nullptr;
}

namespace {

const std::map<std::string, Expr> &resolve_dag_estimate_subs(
    const FuncGraphInfo &dag,
    std::map<std::string, Expr> &fallback_storage) {
    if (!dag.estimate_substitutions.empty() || dag.inferred_args.empty()) {
        return dag.estimate_substitutions;
    }
    fallback_storage = build_argument_estimate_substitutions(dag.inferred_args);
    return fallback_storage;
}

const std::map<std::string, Expr> &filter_definition_estimate_subs(
    const std::map<std::string, Expr> &estimate_subs,
    const std::vector<std::string> &pure_args,
    const Definition &def,
    std::map<std::string, Expr> &filtered_storage) {
    if (estimate_subs.empty()) {
        return estimate_subs;
    }
    bool any_shadowed = false;
    for (const std::string &a : pure_args) {
        if (estimate_subs.find(a) != estimate_subs.end()) {
            any_shadowed = true;
            break;
        }
    }
    if (!any_shadowed && def.defined()) {
        for (const ReductionVariable &rv : def.schedule().rvars()) {
            if (estimate_subs.find(rv.var) != estimate_subs.end()) {
                any_shadowed = true;
                break;
            }
        }
    }
    if (!any_shadowed) {
        return estimate_subs;
    }
    filtered_storage = estimate_subs;
    for (const std::string &a : pure_args) {
        filtered_storage.erase(a);
    }
    if (def.defined()) {
        for (const ReductionVariable &rv : def.schedule().rvars()) {
            filtered_storage.erase(rv.var);
        }
    }
    return filtered_storage;
}

std::optional<int64_t> eval_box_expr_i64(
    const Expr &e,
    const Scope<Interval> &scope,
    bool take_upper,
    const std::map<std::string, Expr> *estimate_subs = nullptr) {
    if (!e.defined()) {
        return std::nullopt;
    }
    Expr simp = (estimate_subs != nullptr && !estimate_subs->empty()) ?
                    substitute_argument_estimates_safe(*estimate_subs, e, /*simplify_if_changed=*/true) :
                    e;
    if (auto ci = as_const_int(simp)) {
        return *ci;
    }
    if (auto cu = as_const_uint(simp)) {
        if (*cu <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return static_cast<int64_t>(*cu);
        }
    }
    simp = simplify(simp);
    if (auto ci = as_const_int(simp)) {
        return *ci;
    }
    if (auto cu = as_const_uint(simp)) {
        if (*cu <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return static_cast<int64_t>(*cu);
        }
    }
    Interval iv = bounds_of_expr_in_scope(simp, scope);
    Expr bound_e = take_upper ? iv.max : iv.min;
    if (!bound_e.defined()) {
        return std::nullopt;
    }
    Expr sub_b = (estimate_subs != nullptr && !estimate_subs->empty()) ?
                     substitute_argument_estimates_safe(*estimate_subs, bound_e, /*simplify_if_changed=*/true) :
                     bound_e;
    Expr sb = simplify(sub_b);
    if (auto ci = as_const_int(sb)) {
        return *ci;
    }
    return std::nullopt;
}

// Identifies producer dimensions whose update stages use non-identity LHS arguments
// (such as RVars or scatter expressions), which Halide's BoundsInference unions to full extent.
// Returns a mask of length `p_dims`.
std::vector<bool> detect_pinned_update_lhs_dims(const FuncNode &producer, size_t p_dims) {
    std::vector<bool> pinned(p_dims, false);
    if (!producer.func.get_contents().defined() || producer.func.updates().empty()) {
        return pinned;
    }
    const auto &p_args = producer.func.args();
    for (const Definition &upd : producer.func.updates()) {
        for (size_t d = 0; d < p_dims && d < upd.args().size(); ++d) {
            const Variable *v = upd.args()[d].as<Variable>();
            if (v == nullptr || v->reduction_domain.defined() || v->param.defined() ||
                d >= p_args.size() || v->name != p_args[d]) {
                pinned[d] = true;
            }
        }
    }
    return pinned;
}

// Builds an interval `Scope` binding scalar/buffer parameter estimates from `estimate_subs` and
// centering `consumer`'s pure dimensions on interior tiles of width `consumer_box_extents`.
Scope<Interval> build_consumer_box_scope(const std::map<std::string, Expr> &estimate_subs,
                                         const FuncNode &consumer,
                                         const std::vector<int64_t> &consumer_box_extents) {
    Scope<Interval> scope;
    for (const auto &[name, val] : estimate_subs) {
        if (val.defined()) {
            scope.push(name, Interval(val, val));
        }
    }

    // Center pure variables in the interior so boundary clamps do not skew steady-state tile extents.
    for (size_t cd = 0; cd < consumer.root_bounds.size(); ++cd) {
        const DimBound &cdb = consumer.root_bounds[cd];
        int64_t ext = (cd < consumer_box_extents.size() && consumer_box_extents[cd] > 0) ?
                          (std::min)(cdb.extent_est, consumer_box_extents[cd]) :
                          cdb.extent_est;
        ext = (std::max)(int64_t{1}, ext);
        const int64_t slack = (std::max)(int64_t{0}, cdb.extent_est - ext);
        int64_t lo = cdb.min_est + slack / 2;
        int64_t hi = lo + ext - 1;
        lo = std::clamp<int64_t>(lo, -100000000, 100000000);
        hi = std::clamp<int64_t>(hi, lo, 100000000);
        scope.push(cdb.var, Interval(Expr(static_cast<int32_t>(lo)),
                                     Expr(static_cast<int32_t>(hi))));
    }
    return scope;
}

// Merges `Internal::box_required` footprints of `producer_name` across `def`'s values,
// LHS args, and predicate (after substituting `estimate_subs` into copied `Expr`s) under
// `parent_scope` extended with `def`'s RVar intervals (narrowed to `fixed_rvar_extents` when
// computed inside an enclosing consumer RVar loop). Expands `merged` in place.
void accumulate_definition_box_required(const Definition &def,
                                        const std::vector<std::string> &pure_args,
                                        const std::string &producer_name,
                                        const Scope<Interval> &parent_scope,
                                        const std::map<std::string, Expr> &estimate_subs,
                                        const FuncValueBounds &func_val_bounds,
                                        const std::map<std::string, int64_t> *fixed_rvar_extents,
                                        Box &merged) {
    if (!def.defined()) {
        return;
    }
    std::map<std::string, Expr> filtered_subs;
    const std::map<std::string, Expr> &active_subs =
        filter_definition_estimate_subs(estimate_subs, pure_args, def, filtered_subs);
    auto sub_est = [&](const Expr &e) -> Expr {
        if (!e.defined() || active_subs.empty()) {
            return e;
        }
        return substitute_argument_estimates_safe(active_subs, e, /*simplify_if_changed=*/true);
    };

    Scope<Interval> st_scope;
    st_scope.set_containing_scope(&parent_scope);
    for (const ReductionVariable &rv : def.schedule().rvars()) {
        Expr rmin_e = sub_est(rv.min);
        Expr rext_e = sub_est(rv.extent);
        int64_t rmin = eval_box_expr_i64(rmin_e, st_scope, false, &active_subs).value_or(0);
        const int64_t full_rext =
            (std::max)(int64_t{1}, eval_box_expr_i64(rext_e, st_scope, true, &active_subs).value_or(16));
        int64_t active_rext = full_rext;
        if (fixed_rvar_extents != nullptr) {
            if (auto fit = fixed_rvar_extents->find(rv.var); fit != fixed_rvar_extents->end()) {
                active_rext = std::clamp<int64_t>(fit->second, 1, full_rext);
            }
        }
        const int64_t slack = (std::max)(int64_t{0}, full_rext - active_rext);
        int64_t lo = std::clamp<int64_t>(rmin + slack / 2, -100000000, 100000000);
        const int64_t hi = std::clamp<int64_t>(lo + active_rext - 1, lo, 100000000);
        st_scope.push(rv.var, Interval(Expr(static_cast<int32_t>(lo)),
                                       Expr(static_cast<int32_t>(hi))));
    }
    for (const Expr &v : def.values()) {
        if (v.defined()) {
            merge_boxes(merged, box_required(sub_est(v), producer_name, st_scope, func_val_bounds));
        }
    }
    for (const Expr &a : def.args()) {
        if (a.defined()) {
            merge_boxes(merged, box_required(sub_est(a), producer_name, st_scope, func_val_bounds));
        }
    }
    if (def.predicate().defined()) {
        merge_boxes(merged,
                    box_required(sub_est(def.predicate()), producer_name, st_scope, func_val_bounds));
    }
}

// Evaluates exact producer box extents via `Internal::box_required` over `consumer`'s IR
// definitions when `consumer` is a non-extern Halide Func and all non-pinned bounds
// simplify to finite constants.
// Writes `exact_ext_out` and returns true on success.
bool try_compute_exact_box_required(const FuncGraphInfo &dag,
                                    const FuncNode &producer,
                                    const FuncNode &consumer,
                                    const std::vector<int64_t> &consumer_box_extents,
                                    const std::map<std::string, int64_t> *fixed_rvar_extents,
                                    const std::vector<bool> &pinned_by_update_lhs,
                                    std::vector<int64_t> &exact_ext_out) {
    if (!consumer.func.get_contents().defined() || is_extern_func(consumer)) {
        return false;
    }
    std::map<std::string, Expr> fallback_subs;
    const std::map<std::string, Expr> &estimate_subs = resolve_dag_estimate_subs(dag, fallback_subs);
    const std::vector<std::string> &c_args = consumer.func.args();
    const size_t p_dims = producer.root_bounds.size();
    auto eval_with_scope = [&](const Scope<Interval> &scope, std::vector<int64_t> &ext_out) -> bool {
        Box merged;
        accumulate_definition_box_required(
            consumer.func.definition(), c_args, producer.name, scope, estimate_subs,
            dag.estimated_func_value_bounds, fixed_rvar_extents, merged);
        for (const Definition &upd : consumer.func.updates()) {
            accumulate_definition_box_required(
                upd, c_args, producer.name, scope, estimate_subs,
                dag.estimated_func_value_bounds, fixed_rvar_extents, merged);
        }
        if (merged.size() != p_dims) {
            return false;
        }
        ext_out.assign(p_dims, 1);
        bool any_dim_bounded = false;
        for (size_t d = 0; d < p_dims; ++d) {
            if (pinned_by_update_lhs[d]) {
                ext_out[d] = (std::max)(int64_t{1}, producer.root_bounds[d].extent_est);
                continue;
            }
            auto bmin = eval_box_expr_i64(merged[d].min, scope, false, &estimate_subs);
            auto bmax = eval_box_expr_i64(merged[d].max, scope, true, &estimate_subs);
            if (!bmin || !bmax || *bmax < *bmin) {
                // Partial data-dependent gather (e.g., `blury(x/8, y/8, zi, c)`): clamp only the
                // unbounded gather axis `d` to its full extent while preserving exact affine/decimated
                // bounds on the remaining axes!
                ext_out[d] = (std::max)(int64_t{1}, producer.root_bounds[d].extent_est);
                continue;
            }
            any_dim_bounded = true;
            const int64_t span = *bmax - *bmin + 1;
            ext_out[d] = std::clamp<int64_t>(
                span, 1, (std::max)(int64_t{1}, producer.root_bounds[d].extent_est));
        }
        return any_dim_bounded;
    };

    Scope<Interval> scope = build_consumer_box_scope(estimate_subs, consumer, consumer_box_extents);
    std::vector<int64_t> exact_ext;
    if (!eval_with_scope(scope, exact_ext)) {
        return false;
    }

    // When a consumer has boundary clamps (e.g. `repeat_edge`) with an overestimated symbolic
    // extent, centering at `consumer.min_est + slack/2` can land past the clamp upper bound and
    // collapse the required span to 1. Also probe starting from the origin `[0, ext-1]` and keep
    // the maximum required span per dimension.
    if (consumer.has_boundary_clamp_select) {
        Scope<Interval> origin_scope;
        origin_scope.set_containing_scope(&scope);
        for (size_t cd = 0; cd < consumer.root_bounds.size(); ++cd) {
            const DimBound &cdb = consumer.root_bounds[cd];
            int64_t ext = (cd < consumer_box_extents.size() && consumer_box_extents[cd] > 0) ?
                              (std::min)(cdb.extent_est, consumer_box_extents[cd]) :
                              cdb.extent_est;
            ext = (std::max)(int64_t{1}, ext);
            const int64_t lo = (std::max)(int64_t{0}, cdb.min_est);
            const int64_t hi = std::clamp<int64_t>(lo + ext - 1, lo, 100000000);
            origin_scope.push(cdb.var, Interval(Expr(static_cast<int32_t>(lo)),
                                                Expr(static_cast<int32_t>(hi))));
        }
        std::vector<int64_t> origin_ext;
        if (eval_with_scope(origin_scope, origin_ext) && origin_ext.size() == exact_ext.size()) {
            for (size_t d = 0; d < exact_ext.size(); ++d) {
                exact_ext[d] = (std::max)(exact_ext[d], origin_ext[d]);
            }
        }
    }

    // Also probe odd-phase shifted coordinates (`lo + 1`) on single-point (`ext == 1`) spatial
    // dimensions when the consumer upsamples or decimates, because evaluating a 1-point box at an
    // even coordinate collapses `{x/2, (x+1)/2}` to span 1 while odd coordinates need span 2.
    bool has_unit_spatial_dim = false;
    for (size_t cd = 0; cd < (std::min)(size_t{2}, consumer_box_extents.size()); ++cd) {
        if (consumer_box_extents[cd] == 1) {
            has_unit_spatial_dim = true;
            break;
        }
    }
    if (has_unit_spatial_dim) {
        Scope<Interval> shifted_scope;
        shifted_scope.set_containing_scope(&scope);
        for (size_t cd = 0; cd < consumer.root_bounds.size(); ++cd) {
            const DimBound &cdb = consumer.root_bounds[cd];
            int64_t ext = (cd < consumer_box_extents.size() && consumer_box_extents[cd] > 0) ?
                              (std::min)(cdb.extent_est, consumer_box_extents[cd]) :
                              cdb.extent_est;
            ext = (std::max)(int64_t{1}, ext);
            const int64_t slack = (std::max)(int64_t{0}, cdb.extent_est - ext);
            const int64_t base_lo = cdb.min_est + slack / 2;
            const int64_t shift = (cd < 2 && ext == 1) ? 1 : 0;
            const int64_t lo = std::clamp<int64_t>(base_lo + shift, -100000000, 100000000);
            const int64_t hi = std::clamp<int64_t>(lo + ext - 1, lo, 100000000);
            shifted_scope.push(cdb.var, Interval(Expr(static_cast<int32_t>(lo)),
                                                 Expr(static_cast<int32_t>(hi))));
        }
        std::vector<int64_t> shifted_ext;
        if (eval_with_scope(shifted_scope, shifted_ext) && shifted_ext.size() == exact_ext.size()) {
            for (size_t d = 0; d < exact_ext.size(); ++d) {
                exact_ext[d] = (std::max)(exact_ext[d], shifted_ext[d]);
            }
        }
    }

    exact_ext_out = std::move(exact_ext);
    return true;
}

// Computes producer box extents from the first matching `EdgeFootprint` on `consumer`
// using rational Jacobian scaling `(scale_num / scale_den)` plus `stencil_span_per_dim` halo,
// falling back to `default_full_ext` on data-dependent gathers or missing edges.
// Sets `*matched_out` (when non-null) to true iff a direct edge matched.
std::vector<int64_t> compute_affine_edge_box_fallback(
    const FuncNode &producer,
    const FuncNode &consumer,
    const std::vector<int64_t> &consumer_box_extents,
    const std::vector<bool> &pinned_by_update_lhs,
    const std::vector<int64_t> &default_full_ext,
    bool *matched_out) {
    std::vector<int64_t> result = default_full_ext;
    const size_t p_dims = producer.root_bounds.size();

    for (const EdgeFootprint &ef : consumer.incoming_edges) {
        if (ef.producer_name != producer.name) {
            continue;
        }
        if (matched_out != nullptr) {
            *matched_out = true;
        }
        if (ef.has_data_dependent_gather) {
            return result;
        }
        for (size_t d = 0; d < p_dims; ++d) {
            if (pinned_by_update_lhs[d]) {
                continue;
            }
            const int64_t c_ext =
                (d < consumer_box_extents.size() && consumer_box_extents[d] > 0) ?
                    consumer_box_extents[d] :
                    (d < consumer.root_bounds.size() ? consumer.root_bounds[d].extent_est : 1);
            const int64_t num = (d < 2) ? (std::max)(1, ef.scale_num) : 1;
            const int64_t den = (d < 2) ? (std::max)(1, ef.scale_den) : 1;
            const int64_t scaled = (c_ext * num + den - 1) / den;
            const int64_t halo =
                (d < ef.stencil_span_per_dim.size() && ef.stencil_span_per_dim[d] > 1) ?
                    (ef.stencil_span_per_dim[d] - 1) :
                    0;
            result[d] = std::clamp<int64_t>(
                scaled + halo, 1, (std::max)(int64_t{1}, producer.root_bounds[d].extent_est));
        }
        break;
    }
    return result;
}

// Computes direct producer box extents for `producer -> consumer` given `consumer_box_extents`,
// preferring exact `Internal::box_required` evaluation and falling back to affine `EdgeFootprint`s.
// Sets `*matched_out` (when non-null) to true iff a direct dependency was resolved.
std::vector<int64_t> compute_direct_producer_box_extents_uncached(
    const FuncGraphInfo &dag,
    const FuncNode &producer,
    const FuncNode &consumer,
    const std::vector<int64_t> &consumer_box_extents,
    const std::map<std::string, int64_t> *fixed_rvar_extents,
    bool *matched_out) {
    if (matched_out != nullptr) {
        *matched_out = false;
    }
    const size_t p_dims = producer.root_bounds.size();
    std::vector<int64_t> full_ext(p_dims, 1);
    for (size_t d = 0; d < p_dims; ++d) {
        full_ext[d] = (std::max)(int64_t{1}, producer.root_bounds[d].extent_est);
    }
    if (p_dims == 0) {
        return full_ext;
    }

    const std::vector<bool> pinned_by_update_lhs = detect_pinned_update_lhs_dims(producer, p_dims);

    std::vector<int64_t> exact_ext;
    if (try_compute_exact_box_required(
            dag, producer, consumer, consumer_box_extents, fixed_rvar_extents, pinned_by_update_lhs, exact_ext)) {
        if (matched_out != nullptr) {
            *matched_out = true;
        }
        return exact_ext;
    }

    return compute_affine_edge_box_fallback(
        producer, consumer, consumer_box_extents, pinned_by_update_lhs, full_ext, matched_out);
}

}  // namespace

// Memoized `compute_direct_producer_box_extents_uncached` (see `BoxQueryCache`).
std::vector<int64_t> compute_direct_producer_box_extents(
    const FuncGraphInfo &dag,
    const FuncNode &producer,
    const FuncNode &consumer,
    const std::vector<int64_t> &consumer_box_extents,
    const std::map<std::string, int64_t> *fixed_rvar_extents,
    bool *matched_out) {
    std::ostringstream key;
    key << producer.name << '|' << consumer.name << '|';
    for (const FuncNode *n : {&producer, &consumer}) {
        for (const DimBound &b : n->root_bounds) {
            key << b.min_est << ',' << b.extent_est << ';';
        }
        key << '|';
    }
    for (int64_t e : consumer_box_extents) {
        key << e << ',';
    }
    key << '|';
    if (fixed_rvar_extents != nullptr) {
        for (const auto &[rv, ext] : *fixed_rvar_extents) {
            key << rv << '=' << ext << ',';
        }
    }
    const std::string k = key.str();
    {
        std::lock_guard<std::mutex> lock(dag.box_cache->mutex);
        auto it = dag.box_cache->entries.find(k);
        if (it != dag.box_cache->entries.end()) {
            if (matched_out != nullptr) {
                *matched_out = it->second.first;
            }
            return it->second.second;
        }
    }
    bool matched = false;
    std::vector<int64_t> res = compute_direct_producer_box_extents_uncached(
        dag, producer, consumer, consumer_box_extents, fixed_rvar_extents, &matched);
    {
        std::lock_guard<std::mutex> lock(dag.box_cache->mutex);
        dag.box_cache->entries.emplace(k, std::make_pair(matched, res));
    }
    if (matched_out != nullptr) {
        *matched_out = matched;
    }
    return res;
}

std::vector<int64_t> compute_exact_producer_box_extents(
    const FuncGraphInfo &dag,
    const FuncNode &producer,
    const FuncNode &consumer,
    const std::vector<int64_t> &consumer_box_extents,
    const std::map<std::string, int64_t> *fixed_rvar_extents) {
    bool direct_matched = false;
    std::vector<int64_t> direct_res = compute_direct_producer_box_extents(
        dag, producer, consumer, consumer_box_extents, fixed_rvar_extents, &direct_matched);

    // Always propagate bounds transitively across intermediate stages (`producer -> ... -> consumer`)
    // in `[producer.topo_index .. consumer.topo_index]` and union with any direct edge `producer -> consumer`
    // so diamond topologies with inlined intermediates (`s1 -> s2 -> s3` + `s1 -> s3`) never under-size
    // ring buffers or `fold_storage` factors.
    const int p_idx = producer.topo_index;
    const int c_idx = consumer.topo_index;
    const int n_nodes = static_cast<int>(dag.nodes.size());
    if (p_idx < 0 || c_idx <= p_idx || c_idx >= n_nodes) {
        return direct_res;
    }

    // Fast path: if `consumer` only has direct edges and `c_idx == p_idx + 1`, no intermediate node exists.
    if (direct_matched && c_idx == p_idx + 1) {
        return direct_res;
    }

    const int span = c_idx - p_idx + 1;
    FuncBitSet active(static_cast<size_t>(span));
    std::vector<std::vector<int64_t>> boxes(span);
    active.set(span - 1);
    boxes[span - 1] = consumer_box_extents;

    for (int v = c_idx; v > p_idx; --v) {
        const int v_slot = v - p_idx;
        if (!active.test(v_slot)) {
            continue;
        }
        const FuncNode &v_node = dag.nodes[v];
        const auto *v_rvar_extents = (v == c_idx) ? fixed_rvar_extents : nullptr;
        detail::for_each_direct_producer_id(dag, v_node, [&](FuncId u_id) {
            if (u_id < p_idx || u_id >= v) {
                return;
            }
            const FuncNode *u_node = dag.node_at(u_id);
            if (u_node == nullptr) {
                return;
            }
            bool edge_ok = false;
            std::vector<int64_t> u_box = compute_direct_producer_box_extents(
                dag, *u_node, v_node, boxes[v_slot], v_rvar_extents, &edge_ok);
            if (!edge_ok) {
                return;
            }
            const int u_slot = u_id - p_idx;
            if (!active.test(u_slot)) {
                active.set(u_slot);
                boxes[u_slot] = std::move(u_box);
            } else {
                if (boxes[u_slot].size() < u_box.size()) {
                    boxes[u_slot].resize(u_box.size(), 1);
                }
                for (size_t d = 0; d < u_box.size(); ++d) {
                    boxes[u_slot][d] = (std::max)(boxes[u_slot][d], u_box[d]);
                }
            }
        });
    }
    if (active.test(0) && !boxes[0].empty()) {
        if (direct_matched) {
            for (size_t d = 0; d < boxes[0].size() && d < direct_res.size(); ++d) {
                boxes[0][d] = (std::max)(boxes[0][d], direct_res[d]);
            }
        }
        return boxes[0];
    }
    return direct_res;
}

uint64_t compute_box_bytes(const FuncNode &producer, const std::vector<int64_t> &box_extents) {
    uint64_t pts = 1ULL;
    for (int64_t e : box_extents) {
        pts = saturating_mul_u64(pts, static_cast<uint64_t>((std::max)(int64_t{1}, e)));
    }
    return saturating_mul_u64(pts, static_cast<uint64_t>((std::max)(1, producer.bytes_per_point)));
}

namespace {

int64_t domain_points(const std::vector<DimBound> &dims) {
    int64_t points = 1;
    for (const DimBound &d : dims) {
        points = saturating_mul_i64(points, (std::max)(int64_t{1}, d.extent_est));
    }
    return points;
}

// The pure stage covers the Func's whole estimated region; an update covers the pure dims its
// LHS iterates times its reduction domain.
int64_t stage_points(const FuncNode &node, const StageAnalysis &sa) {
    return saturating_mul_i64(sa.is_pure ? domain_points(node.root_bounds) : domain_points(sa.pure_dims),
                              domain_points(sa.rvars));
}

int64_t estimated_buffer_bytes(const Argument &arg,
                               const std::map<std::string, Expr> &estimate_subs) {
    const Region &region = arg.argument_estimates.buffer_estimates;
    if (region.empty() || static_cast<int>(region.size()) != arg.dimensions) {
        return 0;
    }
    int64_t points = 1;
    for (const Range &r : region) {
        if (!r.extent.defined()) {
            return 0;
        }
        Expr ext_e = substitute_argument_estimates_safe(
            estimate_subs, r.extent, /*simplify_if_changed=*/true);
        const std::optional<int64_t> extent = as_const_int(simplify(ext_e));
        if (!extent) {
            return 0;
        }
        points = saturating_mul_i64(points, (std::max)(int64_t{1}, *extent));
    }
    return saturating_mul_i64(points, arg.type.bytes());
}

}  // namespace

PipelineWork compute_pipeline_work(const FuncGraphInfo &dag) {
    PipelineWork work;
    std::map<std::string, Expr> fallback_subs;
    const std::map<std::string, Expr> &estimate_subs = resolve_dag_estimate_subs(dag, fallback_subs);
    for (const FuncNode &node : dag.nodes) {
        if (node.is_extern || (node.is_wrapper && node.producers.empty())) {
            continue;
        }
        for (const StageAnalysis &sa : node.stages) {
            StageWork sw;
            sw.func_name = node.name;
            sw.stage_index = sa.stage_index;
            sw.points = stage_points(node, sa);
            sw.ops_per_point = sa.ops;
            work.float_ops += saturating_mul_i64(sw.points, sa.ops.float_ops);
            work.int_ops += saturating_mul_i64(sw.points, sa.ops.int_ops);
            work.narrow_ops += saturating_mul_i64(sw.points, sa.ops.narrow_ops);
            work.transcendental_ops += saturating_mul_i64(sw.points, sa.ops.transcendental_ops);
            work.stages.push_back(std::move(sw));
        }
        if (node.is_output) {
            work.output_bytes += saturating_mul_i64(node.estimated_root_points, node.bytes_per_point);
        }
        for (const EdgeFootprint &e : node.incoming_edges) {
            const FuncNode *producer = e.producer_idx != kInvalidFuncId ?
                                           dag.node_at(e.producer_idx) :
                                           dag.find_node(e.producer_name);
            if (producer == nullptr ||
                std::find(e.data_dependent_dims.begin(), e.data_dependent_dims.end(), true) ==
                    e.data_dependent_dims.end()) {
                continue;
            }
            int64_t per_consumer_point = 1;
            for (size_t d = 0; d < e.data_dependent_dims.size(); ++d) {
                if (e.data_dependent_dims[d]) {
                    per_consumer_point =
                        saturating_mul_i64(per_consumer_point, (std::max)(1, e.distinct_index_exprs_per_dim[d]));
                }
            }
            int64_t consumer_points = node.estimated_root_points;
            if (e.consumer_stage < static_cast<int>(node.stages.size()) &&
                !node.stages[e.consumer_stage].is_pure) {
                consumer_points = stage_points(node, node.stages[e.consumer_stage]);
            }
            GatherWork g;
            g.producer = producer->name;
            g.consumer = node.name;
            g.points_at_root = producer->estimated_root_points;
            g.points_if_recomputed = saturating_mul_i64(consumer_points, per_consumer_point);
            work.gathers.push_back(std::move(g));
        }
    }
    for (const Argument &arg : dag.inferred_args) {
        if (arg.is_buffer()) {
            work.input_bytes += estimated_buffer_bytes(arg, estimate_subs);
        }
    }
    return work;
}

namespace {

bool relation_is_decoupled_on_pure_dim(const AccessRelation &rel, int pure_dim) {
    const uint32_t bit = (pure_dim >= 0 && pure_dim < 32) ? (uint32_t{1} << pure_dim) : 0u;
    for (size_t pd = 0; pd < rel.dims.size(); ++pd) {
        const DimRelation &dr = rel.dims[pd];
        const bool uses_dim = (dr.var_dep_mask & bit) != 0;
        if (static_cast<int>(pd) == pure_dim) {
            if (uses_dim) {
                if (!dr.is_identity_on(pure_dim) || dr.distinct_exprs > 1) {
                    return false;
                }
            } else {
                if (dr.kind == CoordKind::Invariant &&
                    (dr.stencil_span() > 1 || dr.distinct_exprs > 1)) {
                    return false;
                }
                if (dr.is_data_dependent()) {
                    return false;
                }
            }
        } else if (uses_dim) {
            return false;
        }
    }
    return true;
}

// Returns true if `e` references `var_name` outside the index argument lists of
// `Call::Halide` / `Call::Image` loads (e.g. `cast<float>(c)` or `select(c == 0, ...)`).
bool expr_uses_var_outside_call_indices(const Expr &e, const std::string &var_name) {
    if (!e.defined() || var_name.empty()) {
        return false;
    }
    bool used_outside = false;
    const std::set<std::string> var_set{var_name};
    visit_with(
        e,
        [&](auto *self, const Let *op) {
            if (used_outside) {
                return;
            }
            if (expr_uses_any_var(op->value, var_set) &&
                expr_uses_var_outside_call_indices(op->value, var_name)) {
                used_outside = true;
                return;
            }
            if (op->name != var_name && op->body.defined()) {
                op->body.accept(self);
            }
        },
        [&](auto *self, const Call *op) {
            if (used_outside) {
                return;
            }
            if (op->call_type == Call::Halide || op->call_type == Call::Image) {
                return;
            }
            self->visit_base(op);
        },
        [&](auto *, const Variable *op) {
            if (!op->param.defined() && op->name == var_name) {
                used_outside = true;
            }
        });
    return used_outside;
}

int buffer_known_stride1_dim(const Buffer<> &buf) {
    if (!buf.defined() || buf.dimensions() < 2) {
        return -1;
    }
    if (buf.dim(0).stride() == 1) {
        return 0;
    }
    for (int d = 1; d < buf.dimensions(); ++d) {
        if (buf.dim(d).stride() == 1) {
            return d;
        }
    }
    return -1;
}

int parameter_known_stride1_dim(const Parameter &p) {
    if (!p.defined() || !p.is_buffer() || p.dimensions() < 2) {
        return -1;
    }
    if (p.buffer().defined()) {
        return buffer_known_stride1_dim(p.buffer());
    }
    const auto eval_const = [](const Expr &e) -> std::optional<int64_t> {
        return e.defined() ? as_const_int(simplify(e)) : std::nullopt;
    };
    const auto s0 = eval_const(p.stride_constraint(0));
    for (int d = 1; d < p.dimensions(); ++d) {
        const auto sd = eval_const(p.stride_constraint(d));
        if (sd && *sd == 1 && (!s0 || *s0 > 1)) {
            return d;
        }
    }
    if (s0 && *s0 == 1) {
        return 0;
    }
    return -1;
}

void collect_image_calls_in_def(const Definition &def,
                                std::map<std::string, std::vector<std::vector<Expr>>> *site_args_by_image,
                                std::vector<int> *stride1_dims_out) {
    if (!def.defined()) {
        return;
    }
    auto scan = [&](const Expr &root) {
        if (!root.defined()) {
            return;
        }
        Expr unfolded = unfold_small_lets(root);
        visit_with(unfolded, [&](auto *self, const Call *op) {
            if (op->call_type == Call::Image) {
                if (site_args_by_image != nullptr) {
                    (*site_args_by_image)[op->name].push_back(op->args);
                }
                if (stride1_dims_out != nullptr) {
                    int s1 = -1;
                    if (op->image.defined()) {
                        s1 = buffer_known_stride1_dim(op->image);
                    } else if (op->param.defined()) {
                        s1 = parameter_known_stride1_dim(op->param);
                    }
                    if (s1 >= 0) {
                        stride1_dims_out->push_back(s1);
                    }
                }
            }
            self->visit_base(op);
        });
    };
    for (const Expr &v : def.values()) {
        scan(v);
    }
    for (const Expr &a : def.args()) {
        scan(a);
    }
    if (def.predicate().defined()) {
        scan(def.predicate());
    }
}

}  // namespace

bool is_pure_dim_decoupled(const FuncNode &node, int pure_dim) {
    if (node.is_extern || node.stages.size() != 1 || !node.stages[0].is_pure ||
        !node.stages[0].rvars.empty()) {
        return false;
    }
    if (pure_dim < 0 || pure_dim >= 32 ||
        static_cast<size_t>(pure_dim) >= node.root_bounds.size()) {
        return false;
    }
    if (pure_dim < static_cast<int>(node.phase_period_per_dim.size()) &&
        node.phase_period_per_dim[static_cast<size_t>(pure_dim)] > 1) {
        return false;
    }
    if (node.stages[0].algebra.branch_folding.has_select_or_mux) {
        return false;
    }
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (!relation_is_decoupled_on_pure_dim(ef.relation, pure_dim)) {
            return false;
        }
        if (static_cast<size_t>(pure_dim) < ef.distinct_index_exprs_per_dim.size() &&
            ef.distinct_index_exprs_per_dim[static_cast<size_t>(pure_dim)] > 1) {
            return false;
        }
    }
    if (node.func.get_contents().defined() && node.func.has_pure_definition()) {
        const Definition &def = node.func.definition();
        const std::string &pvar = node.root_bounds[static_cast<size_t>(pure_dim)].var;
        for (const Expr &v : def.values()) {
            if (expr_uses_var_outside_call_indices(unfold_small_lets(v), pvar)) {
                return false;
            }
        }
        std::map<std::string, std::vector<std::vector<Expr>>> img_sites;
        collect_image_calls_in_def(def, &img_sites, nullptr);
        if (!img_sites.empty()) {
            const std::vector<std::string> pure_vars = get_pure_storage_args(node);
            for (const auto &[_, sites] : img_sites) {
                const AccessRelation rel = analyze_multi_site_access(pure_vars, {}, sites);
                if (!relation_is_decoupled_on_pure_dim(rel, pure_dim)) {
                    return false;
                }
            }
        }
    }
    return true;
}

bool has_crossed_io_or_edge_stride1(const FuncGraphInfo &dag, const FuncNode &node) {
    for (const StageAnalysis &sa : node.stages) {
        if (sa.has_transposed_access) {
            return true;
        }
    }
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (ef.relation.has_crossed_stride1()) {
            return true;
        }
    }

    // Check direct `Call::Image` relations on `node` (e.g. `buf(y, x)` or `buf(c, x, y)`).
    if (!node.is_extern && node.func.get_contents().defined() && node.func.has_pure_definition()) {
        std::map<std::string, std::vector<std::vector<Expr>>> img_sites;
        collect_image_calls_in_def(node.func.definition(), &img_sites, nullptr);
        if (!img_sites.empty()) {
            const std::vector<std::string> pure_vars = get_pure_storage_args(node);
            for (const auto &[_, sites] : img_sites) {
                if (analyze_multi_site_access(pure_vars, {}, sites).has_crossed_stride1()) {
                    return true;
                }
            }
        }
    }

    // Compare `node`'s output buffer stride-1 axis against upstream input image/buffer stride-1 axes.
    int out_s1 = -1;
    if (node.has_interleaved_output_stride) {
        out_s1 = 1;
        if (node.func.get_contents().defined() && !node.func.output_buffers().empty()) {
            const int detected = parameter_known_stride1_dim(node.func.output_buffers()[0]);
            if (detected >= 1) {
                out_s1 = detected;
            }
        }
    } else if (node.is_output && node.func.get_contents().defined() &&
               !node.func.output_buffers().empty()) {
        out_s1 = parameter_known_stride1_dim(node.func.output_buffers()[0]);
    }

    std::vector<int> upstream_img_s1;
    auto collect_node_img_s1 = [&](const FuncNode &cur) {
        if (!cur.is_extern && cur.func.get_contents().defined()) {
            if (cur.func.has_pure_definition()) {
                collect_image_calls_in_def(cur.func.definition(), nullptr, &upstream_img_s1);
            }
            for (const Definition &upd : cur.func.updates()) {
                collect_image_calls_in_def(upd, nullptr, &upstream_img_s1);
            }
        }
    };

    FuncBitSet seeds;
    const FuncId self_id = resolve_node_id(dag, node);
    if (self_id != kInvalidFuncId && dag.node_at(self_id) == &node) {
        seeds.set(self_id);
    } else {
        collect_node_img_s1(node);
        detail::for_each_direct_producer_id(dag, node, [&](FuncId pid) {
            seeds.set(pid);
        });
    }
    for_each_in_producer_cone(dag, seeds, FuncBitSet{}, collect_node_img_s1);

    if (out_s1 >= 0) {
        for (int img_s1 : upstream_img_s1) {
            if ((out_s1 > 0) != (img_s1 > 0) || (out_s1 > 0 && img_s1 > 0 && out_s1 != img_s1)) {
                return true;
            }
        }
    }
    return false;
}

bool is_zero_alu_alias(const FuncGraphInfo &dag,
                       const FuncNode &node,
                       bool allow_gpu_shared_hub_producer) {
    if (node.stages.size() != 1 || !node.stages[0].is_pure ||
        node.stages[0].ops.total_alu_ops() != 0 || node.stages[0].ops.loads != 1 ||
        node.incoming_edges.size() != 1) {
        return false;
    }
    const FuncNode *pnode = sole_producer_node(dag, node);
    if (!pnode) {
        return false;
    }
    const size_t num_consumers = !pnode->consumer_indices.empty() ?
                                     pnode->consumer_indices.size() :
                                     pnode->consumers.size();
    const bool materialized_producer =
        (pnode->stages.size() >= 2 || pnode->is_structural_cut || !can_inline_func(*pnode) ||
         (allow_gpu_shared_hub_producer && num_consumers >= 2));
    if (!materialized_producer) {
        return false;
    }
    const AccessRelation &rel = node.incoming_edges[0].relation;
    if (rel.call_site_count != 1 || rel.dims.empty()) {
        return false;
    }
    for (size_t d = 0; d < rel.dims.size(); ++d) {
        const DimRelation &dr = rel.dims[d];
        if (!dr.is_identity_on(static_cast<int>(d)) && dr.kind != CoordKind::Invariant) {
            return false;
        }
    }
    return true;
}

bool has_resample_or_stencil_out(const FuncGraphInfo &dag, const FuncNode &node) {
    const FuncId prod_id = resolve_node_id(dag, node);
    bool found = false;
    detail::for_each_direct_consumer_id(dag, node, [&](FuncId cid) {
        if (found) {
            return;
        }
        if (const FuncNode *cnode = dag.node_at(cid)) {
            for (const EdgeFootprint &ef : cnode->incoming_edges) {
                if (edge_matches_producer(ef, prod_id, node.name) &&
                    (ef.is_downsample || ef.is_upsample || !ef.is_pointwise)) {
                    found = true;
                    return;
                }
            }
        }
    });
    return found;
}

bool is_spatially_thread_private(const FuncGraphInfo &dag, const FuncNode &node) {
    const FuncId prod_id = resolve_node_id(dag, node);
    bool ok = true;
    detail::for_each_direct_consumer_id(dag, node, [&](FuncId cid) {
        if (!ok) {
            return;
        }
        const FuncNode *cn = dag.node_at(cid);
        if (!cn) {
            return;
        }
        for (const EdgeFootprint &ef : cn->incoming_edges) {
            if (!edge_matches_producer(ef, prod_id, node.name)) {
                continue;
            }
            if (ef.has_data_dependent_gather || ef.is_upsample || ef.is_downsample || !ef.is_pointwise) {
                ok = false;
                return;
            }
        }
    });
    return ok;
}

bool all_in_subgraph_edges_pointwise(const FuncGraphInfo &dag,
                                     const FuncNode &producer,
                                     const FuncBitSet &sg_mask) {
    const FuncId prod_id = resolve_node_id(dag, producer);
    bool any = false;
    bool all_pw = true;
    detail::for_each_direct_consumer_id(dag, producer, [&](FuncId cid) {
        if (!all_pw || !sg_mask.test(cid)) {
            return;
        }
        const FuncNode *cnode = dag.node_at(cid);
        if (!cnode) {
            return;
        }
        for (const EdgeFootprint &ef : cnode->incoming_edges) {
            if (!edge_matches_producer(ef, prod_id, producer.name)) {
                continue;
            }
            any = true;
            if (!ef.is_pointwise) {
                all_pw = false;
                return;
            }
        }
    });
    return any && all_pw;
}

bool all_in_subgraph_edges_pointwise(const FuncGraphInfo &dag,
                                     const FuncNode &producer,
                                     const std::set<int> &sg_set) {
    FuncBitSet sg_mask(dag.nodes.size());
    for (int idx : sg_set) {
        sg_mask.set(idx);
    }
    return all_in_subgraph_edges_pointwise(dag, producer, sg_mask);
}

bool is_sparse_work_reducing_producer(const FuncGraphInfo &dag,
                                      const FuncNode &node,
                                      double sparse_inline_max_work_ratio) {
    const bool no_consumers = node.consumer_indices.empty() && node.consumers.empty();
    if (sparse_inline_max_work_ratio <= 0.0 || no_consumers ||
        node.estimated_root_points < 64) {
        return false;
    }
    const FuncId prod_id = resolve_node_id(dag, node);
    double total_evals = 0.0;
    bool eligible = true;
    detail::for_each_direct_consumer_id(dag, node, [&](FuncId cid) {
        if (!eligible) {
            return;
        }
        const FuncNode *cnode = dag.node_at(cid);
        if (!cnode || is_extern_func(*cnode)) {
            eligible = false;
            return;
        }
        int sites = 0;
        for (const EdgeFootprint &ef : cnode->incoming_edges) {
            if (!edge_matches_producer(ef, prod_id, node.name)) {
                continue;
            }
            const StageAnalysis *csa = find_stage_analysis(*cnode, ef.consumer_stage);
            if (csa && !csa->rvars.empty()) {
                eligible = false;
                return;
            }
            sites += (std::max)(1, ef.call_site_count);
        }
        total_evals += static_cast<double>((std::max)(1, sites)) *
                       static_cast<double>((std::max<int64_t>)(1, cnode->estimated_root_points));
    });
    if (!eligible) {
        return false;
    }
    return total_evals <= sparse_inline_max_work_ratio *
                              static_cast<double>((std::max<int64_t>)(1, node.estimated_root_points));
}

bool is_cegar_hard_cut(const FuncNode &node) {
    return node.is_output || node.is_extern || node.pyramid_octave >= 1 ||
           node.cut_reason == CutReason::HostOnlyType ||
           node.cut_reason == CutReason::MultiscaleBoundary ||
           node.cut_reason == CutReason::HistogramScatter ||
           node.cut_reason == CutReason::SequentialRecurrence ||
           node.cut_reason == CutReason::DataDependentGather;
}

std::vector<const FuncNode *> find_gather_consumers(
    const FuncGraphInfo &dag,
    const FuncNode &producer,
    const std::set<std::pair<std::string, std::string>> &sparse_gather_edges) {
    const FuncId prod_id = resolve_node_id(dag, producer);
    std::vector<int64_t> prod_exts;
    prod_exts.reserve(producer.root_bounds.size());
    for (const DimBound &db : producer.root_bounds) {
        prod_exts.push_back(db.extent_est);
    }
    std::vector<const FuncNode *> result;
    detail::for_each_direct_consumer_id(dag, producer, [&](FuncId cid) {
        const FuncNode *cn = dag.node_at(cid);
        if (!cn) {
            return;
        }
        bool edge_gathers = sparse_gather_edges.count({producer.name, cn->name}) > 0;
        for (const EdgeFootprint &ef : cn->incoming_edges) {
            if (!edge_matches_producer(ef, prod_id, producer.name)) {
                continue;
            }
            if (ef.has_data_dependent_gather) {
                edge_gathers = true;
                break;
            }
            for (size_t d = 0; d < ef.relation.dims.size() && d < prod_exts.size(); ++d) {
                if (ef.relation.dims[d].is_data_dependent() &&
                    ef.relation.dims[d].distinct_exprs > 0 &&
                    ef.relation.dims[d].distinct_exprs < prod_exts[d]) {
                    edge_gathers = true;
                    break;
                }
            }
            if (edge_gathers) {
                break;
            }
        }
        if (edge_gathers) {
            result.push_back(cn);
        }
    });
    return result;
}

std::vector<int> collect_clone_candidates(const FuncGraphInfo &dag, const FuncNode &focus_node) {
    std::vector<int> candidate_indices = {focus_node.topo_index};
    FuncBitSet seen_cand(dag.nodes.size());
    seen_cand.set(focus_node.topo_index);

    auto for_each_ordered_producer = [&](const FuncNode &n, auto &&visit_prod) {
        if (!n.incoming_edges.empty()) {
            for (const EdgeFootprint &ef : n.incoming_edges) {
                const FuncId pid = ef.producer_idx != kInvalidFuncId ?
                                       ef.producer_idx :
                                       dag.find_node_index(ef.producer_name);
                if (const FuncNode *pn = dag.node_at(pid)) {
                    visit_prod(pid, *pn);
                }
            }
            return;
        }
        detail::for_each_direct_producer_id(dag, n, [&](FuncId pid) {
            if (const FuncNode *pn = dag.node_at(pid)) {
                visit_prod(pid, *pn);
            }
        });
    };

    for_each_ordered_producer(focus_node, [&](FuncId pid, const FuncNode &pn) {
        if (!seen_cand.test(pid)) {
            seen_cand.set(pid);
            candidate_indices.push_back(pid);
        }
        for_each_ordered_producer(pn, [&](FuncId gpid, const FuncNode &) {
            if (!seen_cand.test(gpid)) {
                seen_cand.set(gpid);
                candidate_indices.push_back(gpid);
            }
        });
    });
    return candidate_indices;
}

bool has_directed_path(const FuncGraphInfo &dag, FuncId src_idx, FuncId dst_idx) {
    if (src_idx < 0 || dst_idx < 0 || src_idx > dst_idx ||
        static_cast<size_t>(dst_idx) >= dag.nodes.size()) {
        return false;
    }
    if (src_idx == dst_idx) {
        return true;
    }
    FuncBitSet seeds(dag.nodes.size());
    seeds.set(dst_idx);
    bool found = false;
    for_each_in_producer_cone(dag, seeds, FuncBitSet{}, [&](FuncId uid) -> bool {
        if (uid == src_idx) {
            found = true;
            return false;
        }
        return true;
    });
    return found;
}

bool share_upstream_producer(const FuncGraphInfo &dag, FuncId func_a, FuncId func_b) {
    if (func_a < 0 || func_b < 0 ||
        static_cast<size_t>(func_a) >= dag.nodes.size() ||
        static_cast<size_t>(func_b) >= dag.nodes.size()) {
        return false;
    }
    FuncBitSet seeds_a(dag.nodes.size()), cone_a(dag.nodes.size());
    seeds_a.set(func_a);
    for_each_in_producer_cone(dag, seeds_a, FuncBitSet{}, [&](FuncId uid) {
        if (uid != func_a) {
            cone_a.set(uid);
        }
    });
    if (cone_a.empty()) {
        return false;
    }
    FuncBitSet seeds_b(dag.nodes.size());
    seeds_b.set(func_b);
    bool shared = false;
    for_each_in_producer_cone(dag, seeds_b, FuncBitSet{}, [&](FuncId uid) -> bool {
        if (uid != func_b && cone_a.test(uid)) {
            shared = true;
            return false;
        }
        return true;
    });
    return shared;
}

const FuncNode *find_amx_rhs_operand(const FuncGraphInfo &dag, const FuncNode &prod_node) {
    for (const EdgeFootprint &ef : prod_node.incoming_edges) {
        if (ef.consumer_stage != 1 || ef.relation.dims.size() != 2) {
            continue;
        }
        const FuncNode *cand_p = ef.producer_idx != kInvalidFuncId ?
                                     dag.node_at(ef.producer_idx) :
                                     dag.find_node(ef.producer_name);
        if (!cand_p || is_extern_func(*cand_p) || cand_p->stages.size() != 1 ||
            !cand_p->stages[0].rvars.empty() || cand_p->root_bounds.size() != 2) {
            continue;
        }
        if (ef.relation.dims[0].is_identity_on(0) &&
            ef.relation.dims[1].kind == CoordKind::Affine &&
            ef.relation.dims[1].depends_on_rvar &&
            ef.relation.dims[1].var_ordinal == 2) {
            return cand_p;
        }
    }
    return nullptr;
}

const FuncNode *find_mma_epilogue_node(const FuncGraphInfo &dag,
                                       const FuncNode &prod_node,
                                       int min_tile_n,
                                       int min_tile_m) {
    if (prod_node.is_output) {
        return nullptr;
    }
    const FuncNode *epilogue = nullptr;
    if (prod_node.consumer_indices.size() == 1 &&
        (prod_node.consumers.empty() || prod_node.consumers.size() == 1)) {
        epilogue = dag.node_at(prod_node.consumer_indices[0]);
    } else if (prod_node.consumers.size() == 1) {
        epilogue = dag.find_node(prod_node.consumers[0]);
    }
    if (!epilogue || is_extern_func(*epilogue) || epilogue->stages.size() != 1 ||
        !epilogue->stages[0].rvars.empty() || epilogue->root_bounds.size() != 2) {
        return nullptr;
    }
    const FuncId prod_id = resolve_node_id(dag, prod_node);
    bool is_identity_edge = false;
    for (const EdgeFootprint &ef : epilogue->incoming_edges) {
        if (edge_matches_producer(ef, prod_id, prod_node.name) &&
            ef.relation.is_pointwise_identity()) {
            is_identity_edge = true;
            break;
        }
    }
    if (!is_identity_edge) {
        return nullptr;
    }
    if (epilogue->root_bounds[0].extent_est < min_tile_n ||
        epilogue->root_bounds[1].extent_est < min_tile_m) {
        return nullptr;
    }
    return epilogue;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
