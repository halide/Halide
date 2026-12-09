#include "Helpers.h"

#include "HardwareModel.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

int next_power_of_two_int(int64_t v) {
    if (v <= 1) {
        return 1;
    }
    int64_t p = 1;
    while (p < v && p < (1LL << 30)) {
        p <<= 1;
    }
    return static_cast<int>(p);
}

int clamp_int(int v, int lo, int hi) {
    return (std::max)(lo, (std::min)(hi, v));
}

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

int natural_vector_lanes(const FuncNode &node, const Target &target, const HardwareProfile &hw) {
    Type t = widest_output_type(node);
    int lanes = hw.simd.natural_lanes(t);
    if (lanes <= 0) {
        lanes = target.natural_vector_size(t);
    }
    return clamp_int(lanes, 1, 64);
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
           node.cut_reason == "histogram_scatter" ||
           node.cut_reason == "scatter_consumer_root" ||
           node.cut_reason == "sequential_recurrence" ||
           node.cut_reason == "data_dependent_gather";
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
// Inputs: `node`, `stage_index`. Outputs: `const Definition *`. Side effects: none.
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
// Inputs: `node`, `sa`, `ts`, `var_name`, `fallback_pos`. Outputs: `DimBound`. Side effects: none.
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
// Inputs: `sa`, `var_name`. Outputs: `DimBound`. Side effects: none.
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

TailStrategy select_tail_strategy(int stage_index,
                                  bool is_rvar,
                                  int64_t safe_extent,
                                  int factor,
                                  const Target &target,
                                  bool outer_is_parallel,
                                  bool is_internal_alloc) {
    (void)is_internal_alloc;
    const HardwareModel hm = HardwareModel::from_profile(target, HardwareProfile{});
    if (stage_index >= 1 || is_rvar || hm.caps.is_gpu) {
        return TailStrategy::GuardWithIf;
    }
    if (outer_is_parallel && hm.caps.sanitizer_active) {
        return TailStrategy::GuardWithIf;
    }
    if (safe_extent >= 2 * static_cast<int64_t>(factor)) {
        return TailStrategy::ShiftInwards;
    }
    return TailStrategy::GuardWithIf;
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

bool is_pure_input_boundary_wrapper(const FuncGraphInfo &dag,
                                    const FuncNode &node,
                                    int64_t alu_ops,
                                    int max_ops) {
    if (!can_inline_func(node) || alu_ops > max_ops) {
        return false;
    }
    if (node.producers.empty() && node.estimated_root_points > 256) {
        return true;
    }
    // Derived boundary wrappers (e.g. `BoundaryConditions::repeat_edge` or `select(in_bounds,
    // input(...), 0)`) contain only index clamping/predicates (`Min`/`Max`/`Select`/`Cast`) and no
    // floating-point or multiplicative pixel math (`Mul`/`Div`), unlike color conversions (`gray`).
    if (!node.producers.empty() && node.func.get_contents().defined() && node.func.has_pure_definition()) {
        bool has_pixel_math = false;
        for (const Expr &val : node.func.definition().values()) {
            if (!val.defined()) {
                continue;
            }
            visit_with(
                val,
                [&](auto *self, const Mul *op) {
                    has_pixel_math = true;
                    (void)op;
                },
                [&](auto *self, const Div *op) {
                    has_pixel_math = true;
                    (void)op;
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
    for (int hop = 0; hop < 4 && cur->producers.size() == 1; ++hop) {
        const FuncNode *p = dag.find_node(cur->producers[0]);
        if (!p || !can_inline_func(*p)) {
            return false;
        }
        chain_ops += total_node_alu_ops(*p);
        if (chain_ops > max_ops) {
            return false;
        }
        if (p->producers.empty()) {
            return true;
        }
        cur = p;
    }
    return false;
}

bool all_outgoing_edges_pointwise(const FuncGraphInfo &dag, const FuncNode &producer) {
    for (const std::string &cname : producer.consumers) {
        const FuncNode *cnode = dag.find_node(cname);
        if (!cnode) {
            continue;
        }
        for (const EdgeFootprint &edge : cnode->incoming_edges) {
            if (edge.producer_name == producer.name) {
                if (!edge.is_pointwise || edge.has_data_dependent_gather ||
                    edge.is_downsample || edge.is_upsample) {
                    return false;
                }
            }
        }
    }
    return true;
}

bool any_outgoing_edge_has_gather(const FuncGraphInfo &dag, const FuncNode &producer) {
    for (const std::string &cname : producer.consumers) {
        const FuncNode *cnode = dag.find_node(cname);
        if (!cnode) {
            continue;
        }
        for (const EdgeFootprint &edge : cnode->incoming_edges) {
            if (edge.producer_name == producer.name && edge.has_data_dependent_gather) {
                return true;
            }
        }
    }
    return false;
}

int64_t max_outgoing_stencil_span(const FuncGraphInfo &dag, const FuncNode &producer, int dim_index) {
    int64_t max_span = 1;
    for (const std::string &cname : producer.consumers) {
        const FuncNode *cnode = dag.find_node(cname);
        if (!cnode) {
            continue;
        }
        for (const EdgeFootprint &edge : cnode->incoming_edges) {
            if (edge.producer_name == producer.name &&
                dim_index >= 0 &&
                dim_index < static_cast<int>(edge.stencil_span_per_dim.size())) {
                max_span = (std::max)(max_span, edge.stencil_span_per_dim[dim_index]);
            }
        }
    }
    return max_span;
}

namespace {

// Builds the initial unsplit stage loop nest (RVars innermost, pure dims outermost, matching
// Halide's `Function.cpp` default) and validates any `spec.rfactor` target RVar.
// Inputs: `node`, `trace`, `spec`.
// Side effects: populates `loops`. Outputs: false if `spec.rfactor` is invalid.
bool build_initial_simulated_loops(const FuncNode &node,
                                   const TraceReport *trace,
                                   const StageScheduleSpec &spec,
                                   std::vector<SimulatedLoop> &loops) {
    StageDimsInfo dims_info = extract_stage_dims(node, trace, spec.stage_index);
    loops.clear();
    loops.reserve(dims_info.rvars.size() + dims_info.pure_dims.size());

    // Halide's default unsplit stage order places RVars innermost, then pure dims outermost.
    int rvar_ord = 0;
    for (const DimBound &db : dims_info.rvars) {
        SimulatedLoop sl;
        sl.var = db.var;
        sl.is_rvar = true;
        sl.constant_extent = db.is_constant;
        sl.rvar_ordinal = rvar_ord++;
        sl.origin_rvar = db.var;
        sl.step_extent = 1;
        sl.total_extent_est = (std::max)(int64_t{1}, db.extent_est);
        loops.push_back(std::move(sl));
    }
    for (const DimBound &db : dims_info.pure_dims) {
        SimulatedLoop sl;
        sl.var = db.var;
        sl.is_rvar = false;
        sl.constant_extent = db.is_constant;
        sl.step_extent = 1;
        sl.total_extent_est = (std::max)(int64_t{1}, db.extent_est);
        loops.push_back(std::move(sl));
    }

    if (!spec.rfactor.enabled) {
        return true;
    }
    if (spec.stage_index < 1 || spec.rfactor.factor < 2 || spec.rfactor.rvar_name.empty()) {
        return false;
    }
    for (const SimulatedLoop &sl : loops) {
        if (sl.var == spec.rfactor.rvar_name && sl.is_rvar) {
            return true;
        }
    }
    return false;
}

// Applies `spec.splits` in sequence to `loops`, validating factors, tail strategies
// (updates/RVars require GuardWithIf/Auto; outputs forbid RoundUp), rfactor exclusions,
// and variable uniqueness.
// Inputs: `node`, `spec`. Side effects: mutates `loops` in place. Outputs: false if illegal.
bool apply_simulated_splits(const FuncNode &node,
                            const StageScheduleSpec &spec,
                            std::vector<SimulatedLoop> &loops) {
    for (const SplitDirective &sp : spec.splits) {
        if (sp.factor < 2 || sp.outer_var.empty() || sp.inner_var.empty() ||
            sp.outer_var == sp.inner_var) {
            return false;
        }
        if (spec.rfactor.enabled && sp.old_var == spec.rfactor.rvar_name) {
            return false;
        }
        if ((spec.stage_index >= 1 || sp.is_rvar) &&
            sp.tail != TailStrategy::GuardWithIf && sp.tail != TailStrategy::Auto) {
            return false;
        }
        if (node.is_output && sp.tail == TailStrategy::RoundUp) {
            return false;
        }

        int pos = -1;
        for (int i = 0; i < static_cast<int>(loops.size()); ++i) {
            if (loops[i].var == sp.old_var) {
                pos = i;
                break;
            }
        }
        if (pos < 0 || loops[pos].is_rvar != sp.is_rvar) {
            return false;
        }
        for (int i = 0; i < static_cast<int>(loops.size()); ++i) {
            if (i != pos && (loops[i].var == sp.outer_var || loops[i].var == sp.inner_var)) {
                return false;
            }
        }

        const int64_t f_i64 = (std::max)(int64_t{2}, static_cast<int64_t>(sp.factor));
        const int64_t prev_step = (std::max)(int64_t{1}, loops[pos].step_extent);
        const int64_t prev_total = (std::max)(int64_t{1}, loops[pos].total_extent_est);

        SimulatedLoop outer_l = loops[pos];
        outer_l.var = sp.outer_var;
        outer_l.step_extent = (std::min)(int64_t{1} << 28, prev_step * f_i64);
        outer_l.total_extent_est = (prev_total + f_i64 - 1) / f_i64;

        loops[pos].var = sp.inner_var;
        loops[pos].constant_extent = true;
        loops[pos].total_extent_est = f_i64;
        loops.insert(loops.begin() + pos + 1, std::move(outer_l));
    }
    return true;
}

// Permutes the subset of `loops` named in `spec.reorder_vars` into innermost-to-outermost
// order, verifying uniqueness, rfactor exclusion, and RVar ordering on non-commutative updates.
// Inputs: `node`, `spec`. Side effects: mutates `loops` in place. Outputs: false if illegal.
bool apply_simulated_reorder(const FuncNode &node,
                             const StageScheduleSpec &spec,
                             std::vector<SimulatedLoop> &loops) {
    if (spec.reorder_vars.empty()) {
        return true;
    }
    std::vector<size_t> idx(spec.reorder_vars.size());
    for (size_t i = 0; i < spec.reorder_vars.size(); ++i) {
        if (spec.rfactor.enabled && spec.reorder_vars[i] == spec.rfactor.rvar_name) {
            return false;
        }
        bool found = false;
        for (size_t j = 0; j < loops.size(); ++j) {
            if (loops[j].var == spec.reorder_vars[i]) {
                idx[i] = j;
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
        for (size_t k = 0; k < i; ++k) {
            if (idx[k] == idx[i]) {
                return false;
            }
        }
    }

    std::vector<SimulatedLoop> old_loops = loops;
    std::vector<size_t> sorted = idx;
    std::sort(sorted.begin(), sorted.end());
    for (size_t i = 0; i < spec.reorder_vars.size(); ++i) {
        loops[sorted[i]] = old_loops[idx[i]];
    }

    // Halide forbids reordering distinct RVars unless the update is associative & commutative.
    AssocCheckInfo assoc = check_update_associativity(node, spec.stage_index);
    if (!(assoc.associative && assoc.commutative)) {
        int prev_ord = -1;
        for (const SimulatedLoop &sl : loops) {
            if (sl.is_rvar && sl.rvar_ordinal >= 0) {
                if (sl.rvar_ordinal < prev_ord) {
                    return false;
                }
                prev_ord = sl.rvar_ordinal;
            }
        }
    }
    return true;
}

// Applies `spec.fuses` in sequence to `loops`, pulling `var2` adjacent outside `var1`
// (matching Halide's `Stage::fuse(inner, outer, fused)`) and combining constant-extent flags.
// Inputs: `spec`. Side effects: mutates `loops` in place. Outputs: false if illegal.
bool apply_simulated_fuses(const StageScheduleSpec &spec,
                           std::vector<SimulatedLoop> &loops) {
    for (const FuseDirective &fz : spec.fuses) {
        if (fz.var1.empty() || fz.var2.empty() || fz.fused_var.empty() || fz.var1 == fz.var2) {
            return false;
        }
        int p1 = -1;
        int p2 = -1;
        for (int i = 0; i < static_cast<int>(loops.size()); ++i) {
            if (loops[i].var == fz.var1) {
                p1 = i;
            }
            if (loops[i].var == fz.var2) {
                p2 = i;
            }
        }
        if (p1 < 0 || p2 < 0 || loops[p1].is_rvar != loops[p2].is_rvar) {
            return false;
        }
        for (int i = 0; i < static_cast<int>(loops.size()); ++i) {
            if (i != p1 && i != p2 && loops[i].var == fz.fused_var) {
                return false;
            }
        }
        if (p2 != p1 + 1) {
            SimulatedLoop outer_copy = loops[p2];
            loops.erase(loops.begin() + p2);
            int new_p1 = -1;
            for (int i = 0; i < static_cast<int>(loops.size()); ++i) {
                if (loops[i].var == fz.var1) {
                    new_p1 = i;
                    break;
                }
            }
            loops.insert(loops.begin() + new_p1 + 1, std::move(outer_copy));
            p1 = new_p1;
            p2 = new_p1 + 1;
        }
        loops[p1].var = fz.fused_var;
        loops[p1].constant_extent = loops[p1].constant_extent && loops[p2].constant_extent;
        loops[p1].total_extent_est = (std::min)(int64_t{1} << 28,
                                                (std::max)(int64_t{1}, loops[p1].total_extent_est) *
                                                    (std::max)(int64_t{1}, loops[p2].total_extent_est));
        loops[p1].origin_rvar.clear();
        loops.erase(loops.begin() + p2);
    }
    return true;
}

// Returns false when `spec.reorder_vars` references a post-fuse `fused_var` not yet in `loops`,
// indicating fuses must execute before reorder (e.g. schedules lifted from user pipelines).
// Inputs: `spec`, `loops`. Outputs: bool. Side effects: none.
bool should_reorder_before_fuse(const StageScheduleSpec &spec,
                                const std::vector<SimulatedLoop> &loops) {
    if (spec.fuses.empty() || spec.reorder_vars.empty()) {
        return true;
    }
    for (const std::string &rv : spec.reorder_vars) {
        bool in_loops = false;
        for (const SimulatedLoop &sl : loops) {
            if (sl.var == rv) {
                in_loops = true;
                break;
            }
        }
        if (in_loops) {
            continue;
        }
        for (const FuseDirective &fu : spec.fuses) {
            if (fu.fused_var == rv) {
                return false;
            }
        }
    }
    return true;
}

// Applies `spec.bindings` (Vectorize, Parallel, Unroll, GPUBlock/Thread/Lane) to `loops`,
// enforcing constant extents on Vectorize/Unroll and atomic/race/associativity rules on RVars.
// Inputs: `node`, `spec`. Side effects: mutates `loops` annotations. Outputs: false if illegal.
bool apply_simulated_bindings(const FuncNode &node,
                              const StageScheduleSpec &spec,
                              std::vector<SimulatedLoop> &loops) {
    for (const LoopBinding &lb : spec.bindings) {
        if (spec.rfactor.enabled && lb.var == spec.rfactor.rvar_name) {
            return false;
        }
        int pos = -1;
        for (int i = 0; i < static_cast<int>(loops.size()); ++i) {
            if (loops[i].var == lb.var) {
                pos = i;
                break;
            }
        }
        if (pos < 0 || loops[pos].is_rvar != lb.is_rvar) {
            return false;
        }
        if ((lb.annotation == LoopAnnotation::Vectorize || lb.annotation == LoopAnnotation::Unroll) &&
            !loops[pos].constant_extent) {
            return false;
        }
        if (lb.is_rvar && lb.annotation != LoopAnnotation::Serial && lb.annotation != LoopAnnotation::Unroll) {
            if (!spec.use_atomic && !spec.allow_race_conditions) {
                return false;
            }
            AssocCheckInfo assoc = check_update_associativity(node, spec.stage_index);
            if (spec.use_atomic && (!assoc.associative || !assoc.commutative || assoc.lhs_self_referential)) {
                return false;
            }
        }
        loops[pos].annotation = lb.annotation;
    }
    return true;
}

}  // namespace

SimulatedStage simulate_stage_loops(const FuncNode &node,
                                    const TraceReport *trace,
                                    const StageScheduleSpec &spec) {
    SimulatedStage result;
    std::vector<SimulatedLoop> loops;
    if (!build_initial_simulated_loops(node, trace, spec, loops) ||
        !apply_simulated_splits(node, spec, loops)) {
        result.valid = false;
        return result;
    }

    const bool order_ok = should_reorder_before_fuse(spec, loops) ?
                              (apply_simulated_reorder(node, spec, loops) &&
                               apply_simulated_fuses(spec, loops)) :
                              (apply_simulated_fuses(spec, loops) &&
                               apply_simulated_reorder(node, spec, loops));
    if (!order_ok || !apply_simulated_bindings(node, spec, loops)) {
        result.valid = false;
        return result;
    }

    result.inner_to_outer = std::move(loops);
    return result;
}

bool is_parallel_like_annotation(LoopAnnotation a) {
    return a == LoopAnnotation::Parallel ||
           a == LoopAnnotation::Vectorize ||
           a == LoopAnnotation::GPUBlock ||
           a == LoopAnnotation::GPUThread ||
           a == LoopAnnotation::GPULane;
}

// Collects all non-inlined (consumer_func_index, consumer_stage_index) pairs that
// transitively read `func_idx` through any ComputeInline intermediates.
std::vector<std::pair<int, int>> collect_effective_read_sites(const FuncGraphInfo &dag,
                                                              const ScheduleTree &tree,
                                                              int func_idx) {
    std::vector<std::pair<int, int>> sites;
    std::set<std::pair<int, int>> seen_sites;
    std::set<int> visited_inlined;

    const std::string &orig_name = dag.nodes[func_idx].name;
    std::set<std::string> cloned_consumers;
    if (func_idx >= 0 && func_idx < static_cast<int>(tree.funcs.size())) {
        for (const VirtualStageSpec &vn : tree.funcs[func_idx].virtual_nodes) {
            if (vn.kind == VirtualNodeKind::SplitCone) {
                for (const std::string &cn : vn.consumer_funcs) {
                    cloned_consumers.insert(cn);
                }
            }
        }
    }
    std::vector<int> worklist = {func_idx};

    while (!worklist.empty()) {
        int cur_idx = worklist.back();
        worklist.pop_back();
        const FuncNode &cur_node = dag.nodes[cur_idx];

        for (const std::string &cons_name : cur_node.consumers) {
            if (cur_idx == func_idx && cloned_consumers.count(cons_name) > 0) {
                continue;
            }
            const FuncNode *cons_node = dag.find_node(cons_name);
            if (!cons_node) {
                continue;
            }
            int cons_idx = cons_node->topo_index;
            if (cons_name == orig_name) {
                // Self-reads in update stages belong to `produce orig_name` itself.
                continue;
            }
            if (cons_idx >= 0 && cons_idx < static_cast<int>(tree.funcs.size()) &&
                tree.funcs[cons_idx].placement == PlacementKind::ComputeInline) {
                if (visited_inlined.insert(cons_idx).second) {
                    worklist.push_back(cons_idx);
                }
                continue;
            }

            bool matched_edge = false;
            for (const EdgeFootprint &edge : cons_node->incoming_edges) {
                if (edge.producer_name == cur_node.name) {
                    matched_edge = true;
                    std::pair<int, int> key{cons_idx, edge.consumer_stage};
                    if (seen_sites.insert(key).second) {
                        sites.push_back(key);
                    }
                }
            }
            if (!matched_edge) {
                std::pair<int, int> key{cons_idx, 0};
                if (seen_sites.insert(key).second) {
                    sites.push_back(key);
                }
            }
        }
    }

    return sites;
}

std::vector<ScopeEntry> longest_common_scope_prefix(const std::vector<std::vector<ScopeEntry>> &paths) {
    if (paths.empty()) {
        return {};
    }
    std::vector<ScopeEntry> prefix = paths[0];
    for (size_t i = 1; i < paths.size(); ++i) {
        size_t len = (std::min)(prefix.size(), paths[i].size());
        size_t match = 0;
        while (match < len && prefix[match] == paths[i][match]) {
            ++match;
        }
        prefix.resize(match);
        if (prefix.empty()) {
            break;
        }
    }
    return prefix;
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

int max_live_ssa_unroll(const FuncNode &node,
                        int stage_index,
                        const HardwareProfile &hw,
                        bool is_gpu,
                        double reg_utilization_cap) {
    const int avail_regs = is_gpu ?
                               (std::max)(16, hw.gpu.max_registers_per_thread > 0 ?
                                                  (std::min)(64, hw.gpu.max_registers_per_thread) :
                                                  32) :
                               (std::max)(8, hw.simd.num_vector_registers);
    const StageAnalysis *sa = find_stage_analysis(node, stage_index);
    const int live_ssa = sa ? (std::max)(2, sa->live_ssa_values) :
                              (std::max)(2, node.num_tuple_elements + 2);
    const int cap = static_cast<int>(std::floor(
        reg_utilization_cap * static_cast<double>(avail_regs) / static_cast<double>(live_ssa)));
    return clamp_int(cap, 1, 8);
}

namespace {

int snap_to_quantum(int val, int q, int max_val) {
    q = (std::max)(1, q);
    if (q >= max_val) {
        return (std::max)(1, max_val);
    }
    int snapped = ((val + q / 2) / q) * q;
    if (snapped < q) {
        snapped = q;
    }
    if (snapped > max_val) {
        snapped = (max_val / q) * q;
        if (snapped < 1) {
            snapped = (std::max)(1, max_val);
        }
    }
    return snapped;
}

int nearest_aligned_divisor(int64_t extent, int target, int q) {
    if (extent <= 1 || target <= 0) {
        return 0;
    }
    q = (std::max)(1, q);
    const int lo = (std::max)(q, target / 2);
    const int hi = static_cast<int>((std::min)(extent, static_cast<int64_t>(target) * 2));
    int best = 0;
    int best_dist = std::numeric_limits<int>::max();
    // Search multiples of q in [lo, hi] that divide `extent` exactly.
    int start = ((lo + q - 1) / q) * q;
    if (hi >= start && (hi - start) / q <= 256) {
        for (int d = start; d <= hi; d += q) {
            if (d >= 1 && extent % d == 0) {
                int dist = std::abs(d - target);
                if (dist < best_dist) {
                    best_dist = dist;
                    best = d;
                }
            }
        }
    }
    return best;
}

std::optional<int64_t> eval_box_expr_i64(const Expr &e, const Scope<Interval> &scope, bool take_upper) {
    if (!e.defined()) {
        return std::nullopt;
    }
    Expr simp = simplify(e);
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
    Expr sb = simplify(bound_e);
    if (auto ci = as_const_int(sb)) {
        return *ci;
    }
    return std::nullopt;
}

}  // namespace

std::vector<int> synthesize_inner_vector_factors(int64_t extent,
                                                 int elem_bytes,
                                                 int natural_v,
                                                 int cache_line_bytes,
                                                 int max_vec_mult) {
    const int v = (std::max)(1, natural_v);
    const int64_t ext = (std::max)(int64_t{1}, extent);
    if (ext <= 1 || v <= 1) {
        return {1};
    }

    std::set<int> cands;
    cands.insert(effective_vector_lanes(v, ext));

    const int max_m = clamp_int(max_vec_mult, 1, 8);
    for (int m = 1; m <= max_m; m *= 2) {
        int kv = v * m;
        if (kv <= ext) {
            cands.insert(kv);
        }
    }

    const int cl_elems = (std::max)(v, cache_line_bytes / (std::max)(1, elem_bytes));
    if (cl_elems <= ext && cl_elems <= v * max_m && (cl_elems % v) == 0) {
        cands.insert(cl_elems);
    }

    // Exact divisor of `ext` that is a multiple of `v` up to `v * max_m`.
    for (int m = 1; m <= max_m; ++m) {
        int kv = v * m;
        if (kv <= ext && (ext % kv) == 0) {
            cands.insert(kv);
        }
    }

    return std::vector<int>(cands.begin(), cands.end());
}

std::vector<int> synthesize_outer_tile_factors(int64_t extent,
                                               int align_quantum,
                                               int64_t row_stride_bytes,
                                               int active_buffers,
                                               const HardwareProfile &hw,
                                               const GrammarTuningConfig &gtune) {
    const int max_ext = static_cast<int>((std::min)(int64_t{4096}, (std::max)(int64_t{1}, extent)));
    if (max_ext <= 1) {
        return {1};
    }
    const int q = clamp_int(align_quantum, 1, max_ext);
    const int64_t stride_b = (std::max)(int64_t{64}, row_stride_bytes);
    const int64_t n_buf = (std::max)(1, active_buffers);
    const int64_t l1_b = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                             hw.cache_hierarchy.l1d_bytes_per_core :
                             32768;
    const int smt = (std::max)(1, hw.core_topology.smt_threads_per_core);
    const int cluster = hw.cache_hierarchy.l2_shared_across_cluster ?
                            (std::max)(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                            1;
    const int64_t l2_per_thread = (hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                       hw.cache_hierarchy.l2_bytes_per_core :
                                       1048576) /
                                  (std::max)(1, cluster * smt);
    const int64_t page_b = hw.cache_hierarchy.page_size_bytes > 0 ?
                               hw.cache_hierarchy.page_size_bytes :
                               4096;
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());

    // Collect principled hardware & partition boundary targets.
    std::vector<int> anchors;
    const double l1_frac = gtune.l1d_budget_fraction > 0.0 ? gtune.l1d_budget_fraction : 0.75;
    const double l2_frac = gtune.l2_budget_fraction > 0.0 ? gtune.l2_budget_fraction : 0.85;
    const int b_l1 = clamp_int(
        static_cast<int>((static_cast<double>(l1_b) * l1_frac) / static_cast<double>(n_buf * stride_b)),
        1, max_ext);
    const int b_l2 = clamp_int(
        static_cast<int>((static_cast<double>(l2_per_thread) * l2_frac) / static_cast<double>(n_buf * stride_b)),
        1, max_ext);
    const int b_page = clamp_int(static_cast<int>(page_b / stride_b), 1, max_ext);
    anchors.push_back(b_page);
    anchors.push_back(b_l1);
    anchors.push_back(b_l2);

    const int p_cores = (std::max)(1, hw.core_topology.performance_cores);
    const int sqrt_cores = (std::max)(2, static_cast<int>(std::llround(std::sqrt(static_cast<double>(p_cores)))));
    const int sqrt_threads = (std::max)(2, static_cast<int>(std::llround(std::sqrt(static_cast<double>(eff_threads)))));
    for (int g_div : {sqrt_cores, sqrt_threads, sqrt_cores * 2}) {
        if (g_div >= 2) {
            anchors.push_back(clamp_int(static_cast<int>((extent + g_div - 1) / g_div), 1, max_ext));
        }
    }

    for (int wave : {1, 2, 4}) {
        int denom = eff_threads * wave;
        int b_wave = clamp_int(static_cast<int>((extent + denom - 1) / denom), 1, max_ext);
        anchors.push_back(b_wave);
    }

    std::set<int> raw;
    // Include minimal quantum strip (q or 1) for L1 single-strip fusion.
    raw.insert(q);

    for (int a : anchors) {
        int sq = snap_to_quantum(a, q, max_ext);
        raw.insert(sq);
        int div = nearest_aligned_divisor(extent, a, q);
        if (div >= q && div <= max_ext) {
            raw.insert(div);
        }
        int p2_hi = next_power_of_two_int(a);
        int p2_lo = (std::max)(1, p2_hi / 2);
        raw.insert(snap_to_quantum(p2_lo, q, max_ext));
        raw.insert(snap_to_quantum(p2_hi, q, max_ext));
    }

    std::vector<int> sorted(raw.begin(), raw.end());
    const int cap = (std::max)(2, gtune.max_splits_per_axis);
    if (static_cast<int>(sorted.size()) <= cap) {
        return sorted;
    }

    // Evenly stratify across the log-spaced spanning set so every hardware regime is represented.
    std::vector<int> stratified;
    stratified.reserve(static_cast<size_t>(cap));
    for (int i = 0; i < cap; ++i) {
        size_t pos = static_cast<size_t>(
            std::llround(static_cast<double>(i) * static_cast<double>(sorted.size() - 1) /
                         static_cast<double>(cap - 1)));
        if (stratified.empty() || stratified.back() != sorted[pos]) {
            stratified.push_back(sorted[pos]);
        }
    }
    return stratified;
}

std::vector<int> synthesize_rfactor_splits(int64_t rvar_extent,
                                           int64_t pure_parallelism,
                                           int64_t target_parallelism,
                                           int natural_v) {
    const int max_rf = static_cast<int>((std::min)(int64_t{64}, (std::max)(int64_t{2}, rvar_extent)));
    if (rvar_extent < 4) {
        return {};
    }
    const int64_t deficit = (target_parallelism + (std::max)(int64_t{1}, pure_parallelism) - 1) /
                            (std::max)(int64_t{1}, pure_parallelism);
    const int target_rf = clamp_int(static_cast<int>(deficit), 2, max_rf);

    std::set<int> cands;
    int div = nearest_aligned_divisor(rvar_extent, target_rf, 1);
    if (div >= 2 && div <= max_rf) {
        cands.insert(div);
    }
    cands.insert(clamp_int(next_power_of_two_int(target_rf), 2, max_rf));
    if (natural_v >= 2 && natural_v <= max_rf) {
        cands.insert(natural_v);
    }
    return std::vector<int>(cands.begin(), cands.end());
}

namespace {

// Identifies producer dimensions whose update stages use non-identity LHS arguments
// (such as RVars or scatter expressions), which Halide's BoundsInference unions to full extent.
// Inputs: `producer`, `p_dims`. Outputs: boolean mask of length `p_dims`. Side effects: none.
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

// Builds an interval `Scope` binding scalar/buffer parameter estimates from `dag` and
// centering `consumer`'s pure dimensions on interior tiles of width `consumer_box_extents`.
// Inputs: `dag`, `consumer`, `consumer_box_extents`. Outputs: `Scope<Interval>`. Side effects: none.
Scope<Interval> build_consumer_box_scope(const FuncGraphInfo &dag,
                                         const FuncNode &consumer,
                                         const std::vector<int64_t> &consumer_box_extents) {
    Scope<Interval> scope;
    for (const Argument &arg : dag.inferred_args) {
        if (!arg.is_buffer() && arg.argument_estimates.scalar_estimate.defined()) {
            if (auto sv = as_const_int(simplify(arg.argument_estimates.scalar_estimate))) {
                Expr e = Int(32).can_represent(*sv) ? Expr(static_cast<int32_t>(*sv)) : Expr();
                if (e.defined()) {
                    scope.push(arg.name, Interval(e, e));
                }
            }
            continue;
        }
        if (!arg.is_buffer()) {
            continue;
        }
        for (size_t bd = 0; bd < arg.argument_estimates.buffer_estimates.size(); ++bd) {
            const auto &br = arg.argument_estimates.buffer_estimates[bd];
            auto bm = br.min.defined() ? as_const_int(simplify(br.min)) : std::optional<int64_t>(0);
            auto be = br.extent.defined() ? as_const_int(simplify(br.extent)) : std::optional<int64_t>();
            if (bm && be) {
                scope.push(arg.name + ".min." + std::to_string(bd),
                           Interval(Expr(static_cast<int32_t>(*bm)), Expr(static_cast<int32_t>(*bm))));
                scope.push(arg.name + ".extent." + std::to_string(bd),
                           Interval(Expr(static_cast<int32_t>(*be)), Expr(static_cast<int32_t>(*be))));
            }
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
// LHS args, and predicate under `parent_scope` extended with `def`'s RVar intervals
// (narrowed to `fixed_rvar_extents` when computed inside an enclosing consumer RVar loop).
// Inputs: `def`, `producer_name`, `parent_scope`, `fixed_rvar_extents`.
// Side effects: expands `merged` in place.
void accumulate_definition_box_required(const Definition &def,
                                        const std::string &producer_name,
                                        const Scope<Interval> &parent_scope,
                                        const std::map<std::string, int64_t> *fixed_rvar_extents,
                                        Box &merged) {
    if (!def.defined()) {
        return;
    }
    Scope<Interval> st_scope;
    st_scope.set_containing_scope(&parent_scope);
    for (const ReductionVariable &rv : def.schedule().rvars()) {
        int64_t rmin = eval_box_expr_i64(rv.min, st_scope, false).value_or(0);
        const int64_t full_rext = (std::max)(int64_t{1}, eval_box_expr_i64(rv.extent, st_scope, true).value_or(16));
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
            merge_boxes(merged, box_required(v, producer_name, st_scope));
        }
    }
    for (const Expr &a : def.args()) {
        if (a.defined()) {
            merge_boxes(merged, box_required(a, producer_name, st_scope));
        }
    }
    if (def.predicate().defined()) {
        merge_boxes(merged, box_required(def.predicate(), producer_name, st_scope));
    }
}

// Evaluates exact producer box extents via `Internal::box_required` over `consumer`'s IR
// definitions when `consumer` is a non-extern Halide Func and all non-pinned bounds
// simplify to finite constants.
// Inputs: `dag`, `producer`, `consumer`, `consumer_box_extents`, `fixed_rvar_extents`, `pinned_by_update_lhs`.
// Side effects: writes `exact_ext_out` on success. Outputs: true if exact box succeeded.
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
    const size_t p_dims = producer.root_bounds.size();
    Scope<Interval> scope = build_consumer_box_scope(dag, consumer, consumer_box_extents);

    Box merged;
    accumulate_definition_box_required(
        consumer.func.definition(), producer.name, scope, fixed_rvar_extents, merged);
    for (const Definition &upd : consumer.func.updates()) {
        accumulate_definition_box_required(
            upd, producer.name, scope, fixed_rvar_extents, merged);
    }
    if (merged.size() != p_dims) {
        return false;
    }

    std::vector<int64_t> exact_ext(p_dims, 1);
    bool any_dim_bounded = false;
    for (size_t d = 0; d < p_dims; ++d) {
        if (pinned_by_update_lhs[d]) {
            exact_ext[d] = (std::max)(int64_t{1}, producer.root_bounds[d].extent_est);
            continue;
        }
        auto bmin = eval_box_expr_i64(merged[d].min, scope, false);
        auto bmax = eval_box_expr_i64(merged[d].max, scope, true);
        if (!bmin || !bmax || *bmax < *bmin) {
            // Partial data-dependent gather (e.g., `blury(x/8, y/8, zi, c)`): clamp only the
            // unbounded gather axis `d` to its full extent while preserving exact affine/decimated
            // bounds on the remaining axes!
            exact_ext[d] = (std::max)(int64_t{1}, producer.root_bounds[d].extent_est);
            continue;
        }
        any_dim_bounded = true;
        const int64_t span = *bmax - *bmin + 1;
        exact_ext[d] = std::clamp<int64_t>(
            span, 1, (std::max)(int64_t{1}, producer.root_bounds[d].extent_est));
    }
    if (!any_dim_bounded) {
        return false;
    }

    exact_ext_out = std::move(exact_ext);
    return true;
}

// Computes producer box extents from the first matching `EdgeFootprint` on `consumer`
// using rational Jacobian scaling `(scale_num / scale_den)` plus `stencil_span_per_dim` halo,
// falling back to `default_full_ext` on data-dependent gathers or missing edges.
// Inputs: `producer`, `consumer`, `consumer_box_extents`, `pinned_by_update_lhs`, `default_full_ext`.
// Side effects: sets `*matched_out` (when non-null) to true iff a direct edge matched.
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
// Inputs: `dag`, `producer`, `consumer`, `consumer_box_extents`.
// Side effects: sets `*matched_out` (when non-null) to true iff a direct dependency was resolved.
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
    std::vector<bool> active(span, false);
    std::vector<std::vector<int64_t>> boxes(span);
    active[span - 1] = true;
    boxes[span - 1] = consumer_box_extents;

    for (int v = c_idx; v > p_idx; --v) {
        const int v_slot = v - p_idx;
        if (!active[v_slot]) {
            continue;
        }
        const FuncNode &v_node = dag.nodes[v];
        const auto *v_rvar_extents = (v == c_idx) ? fixed_rvar_extents : nullptr;
        for (const std::string &u_name : v_node.producers) {
            const FuncNode *u_node = dag.find_node(u_name);
            if (u_node == nullptr || u_node->topo_index < p_idx || u_node->topo_index >= v) {
                continue;
            }
            bool edge_ok = false;
            std::vector<int64_t> u_box = compute_direct_producer_box_extents(
                dag, *u_node, v_node, boxes[v_slot], v_rvar_extents, &edge_ok);
            if (!edge_ok) {
                continue;
            }
            const int u_slot = u_node->topo_index - p_idx;
            if (!active[u_slot]) {
                active[u_slot] = true;
                boxes[u_slot] = std::move(u_box);
            } else {
                if (boxes[u_slot].size() < u_box.size()) {
                    boxes[u_slot].resize(u_box.size(), 1);
                }
                for (size_t d = 0; d < u_box.size(); ++d) {
                    boxes[u_slot][d] = (std::max)(boxes[u_slot][d], u_box[d]);
                }
            }
        }
    }
    if (active[0] && !boxes[0].empty()) {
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
        uint64_t u_ext = static_cast<uint64_t>((std::max)(int64_t{1}, e));
        if (pts > std::numeric_limits<uint64_t>::max() / u_ext) {
            return std::numeric_limits<uint64_t>::max();
        }
        pts *= u_ext;
    }
    uint64_t bpp = static_cast<uint64_t>((std::max)(1, producer.bytes_per_point));
    if (pts > std::numeric_limits<uint64_t>::max() / bpp) {
        return std::numeric_limits<uint64_t>::max();
    }
    return pts * bpp;
}

// Invariant 8 (Hardware-Parametric Warp-Lane Mapping) — Backend Capability Guard.
// Approach: Checks whether `target` and `hw.gpu` support Halide's `ForType::GPULane`
//   (`LowerWarpShuffles`), which requires fixed-width lockstep warp/SIMD-group shuffles.
// Key Points:
//   - Halide's `LowerWarpShuffles` supports `DeviceAPI::CUDA` and `DeviceAPI::Metal` on ARM
//     (Apple Silicon 32-wide SIMD-groups); shader backends (`D3D12Compute`, `Vulkan`, `OpenCL`,
//     `WebGPU`) assert against `ForType::GPULane` and instead use `GPUThread` + `Vectorize`.
//   - Inputs: `target`, `hw`. Outputs: true if `gpu_lanes` is supported. Side effects: none.
bool target_supports_gpu_lanes(const Target &target, const HardwareProfile &hw) {
    return HardwareModel::from_profile(target, hw).caps.supports_gpu_lanes;
}

int compute_gpu_vector_load_lanes(const FuncNode &node,
                                  const Target &target,
                                  const HardwareProfile &hw,
                                  int64_t dim0_extent,
                                  int threads_x) {
    const HardwareModel hwm = HardwareModel::from_profile(target, hw);
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const int max_load_bytes = hw.gpu.max_vector_load_bytes > 0 ? hw.gpu.max_vector_load_bytes : 16;
    int raw_lanes = max_load_bytes / elem_bytes;
    raw_lanes = (std::min)(raw_lanes, hwm.caps.max_shader_vector_lanes);
    int pow2_lanes = 1;
    while (pow2_lanes * 2 <= raw_lanes) {
        pow2_lanes *= 2;
    }
    const int eff_tx = (std::max)(1, threads_x);
    while (pow2_lanes > 1 && dim0_extent < static_cast<int64_t>(eff_tx) * pow2_lanes) {
        pow2_lanes /= 2;
    }
    return pow2_lanes;
}

// Invariant 7 (Coprime Stride Padding: `gcd(RowStride, N_banks_or_sets) = 1`) — Stride Synthesizer.
// Approach: Synthesizes an `.align_storage(dim_0, modulus)` element stride that preserves vector
//   and cache-line alignment while breaking power-of-two stride aliasing across GPU shared-memory
//   banks (`hw.gpu.shared_memory_banks`) or CPU L1D cache sets (`hw.cache_hierarchy.l1d_set_stride_bytes`).
// Key Points:
//   - On GPU `GPUShared` 2D+ panels: rounds `box_extents[0]` up to quantum `Q = max(base_align_elems,
//     shared_bank_width_bytes / sizeof(T))`; if bank stride `S_b = (E0 * sizeof(T)) / bank_width`
//     has `gcd(S_b, N_banks) >= 4 * max(1, (Q * sizeof(T)) / bank_width)`, pads by `+Q` when
//     fractional overhead `Q / E0 <= gtune.coprime_pad_max_overhead_ratio`.
//   - On CPU 2D+ tiles/rings: rounds `box_extents[0]` up to cache-line quantum `Q_cl = max(base_align_elems,
//     cache_line_bytes / sizeof(T))`; if byte stride `E0 * sizeof(T)` aliases L1D set stride
//     (`gcd(stride_bytes, l1d_set_stride_bytes) >= l1d_set_stride_bytes / 2`), pads by `+Q_cl`
//     (making row stride an odd number of cache lines, coprime to $2^k$ cache sets).
//   - Inputs: `node`, `box_extents`, `is_gpu_shared`, `base_align_elems`, `hw`, `gtune`.
//   - Outputs: alignment modulus in elements (`base_align_elems` when no padding is needed).
int compute_coprime_stride_modulus(const FuncNode &node,
                                   const std::vector<int64_t> &box_extents,
                                   bool is_gpu_shared,
                                   int base_align_elems,
                                   const HardwareProfile &hw,
                                   const GrammarTuningConfig &gtune) {
    const int base_q = (std::max)(1, base_align_elems);
    if (box_extents.size() < 2 || box_extents[1] < 2 || gtune.coprime_pad_max_overhead_ratio <= 0.0) {
        return is_gpu_shared ? 0 : base_q;
    }
    const int elem_bytes = (std::max)(1, widest_output_type(node).bytes());
    const int64_t raw_e0 = box_extents[0];
    if (raw_e0 <= 0 || raw_e0 > 16384) {
        return is_gpu_shared ? 0 : base_q;
    }

    if (is_gpu_shared) {
        const int banks = hw.gpu.shared_memory_banks > 0 ? hw.gpu.shared_memory_banks : 32;
        const int bank_bytes = hw.gpu.shared_bank_width_bytes > 0 ? hw.gpu.shared_bank_width_bytes : 4;
        const int q = (std::max)(base_q, (std::max)(1, bank_bytes / elem_bytes));
        const int64_t aligned_e0 = ((raw_e0 + q - 1) / q) * q;
        if (aligned_e0 < 8) {
            return 0;
        }
        const int64_t bank_stride = (aligned_e0 * elem_bytes) / bank_bytes;
        const int64_t min_gcd = 4 * (std::max)(int64_t{1}, static_cast<int64_t>(q * elem_bytes) / bank_bytes);
        if (bank_stride > 0 && std::gcd(bank_stride, static_cast<int64_t>(banks)) >= min_gcd &&
            static_cast<double>(q) <= gtune.coprime_pad_max_overhead_ratio * static_cast<double>(aligned_e0)) {
            return static_cast<int>(aligned_e0 + q);
        }
        return 0;
    }

    const int cl_bytes = hw.cache_hierarchy.cache_line_bytes > 0 ? hw.cache_hierarchy.cache_line_bytes : 64;
    const uint64_t set_stride = hw.cache_hierarchy.l1d_set_stride_bytes > 0 ?
                                    hw.cache_hierarchy.l1d_set_stride_bytes :
                                    4096ULL;
    const int q_cl = (std::max)(base_q, cl_bytes / elem_bytes);
    const int64_t aligned_e0 = ((raw_e0 + q_cl - 1) / q_cl) * q_cl;
    if (aligned_e0 < 32) {
        return base_q;
    }
    const uint64_t row_bytes = static_cast<uint64_t>(aligned_e0) * static_cast<uint64_t>(elem_bytes);
    if (set_stride >= 512 && std::gcd(row_bytes, set_stride) >= (set_stride / 2ULL) &&
        static_cast<double>(q_cl) <= gtune.coprime_pad_max_overhead_ratio * static_cast<double>(aligned_e0)) {
        return static_cast<int>(aligned_e0 + q_cl);
    }
    return base_q;
}

// Codegen-time tail canonicalization, applied to a tree only where it is compiled (candidate
// evaluation and the emitted winner) -- never during enumeration or analytical ranking, whose cost
// models assume the tails the grammar generated.
//
// Rewrites `ShiftInwards` / `Auto` tails on the pure stage of every `round_up_safe` intermediate to
// `RoundUp`. Both strategies compute ceil(E/F)*F points (ShiftInwards recomputes an overlapping last
// block), so the rewrite is compute-neutral: RoundUp only pads the allocation by < F per dimension and
// drops the clamped min/max chains ShiftInwards threads through sliding-window, storage-folding and
// allocation bounds inference -- the dominant lowering cost on deep fused CPU pipelines. Update
// stages keep their `GuardWithIf` tails: their extents are unknown here, so RoundUp is not
// compute-neutral there. Folded and explicitly bounded dimensions keep their tails (their footprint
// must not grow), as do `compute_with` members (loop structures must stay aligned) and user-locked
// stages. Idempotent.
void promote_round_up_tails(ScheduleTree &tree, const FuncGraphInfo &dag) {
    std::set<std::string> compute_with_members;
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (!fs.compute_with_func.empty()) {
            compute_with_members.insert(fs.func_name);
            compute_with_members.insert(fs.compute_with_func);
        }
    }
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        if (!node.round_up_safe || spec.placement == PlacementKind::ComputeInline ||
            spec.has_lock(ScheduleLock::Stages) || compute_with_members.count(node.name)) {
            continue;
        }
        std::set<std::string> pinned_dims;
        if (spec.fold_storage.has_value()) {
            pinned_dims.insert(spec.fold_storage->dim_var);
        }
        for (const BoundExtentSpec &b : spec.bound_extents) {
            pinned_dims.insert(b.dim_var);
        }
        const std::vector<std::string> pure_args = get_pure_storage_args(node);
        for (StageScheduleSpec &st : spec.stages) {
            if (st.stage_index != 0) {
                continue;
            }
            std::map<std::string, std::string> root_dim;  // split-derived var -> pure dim it came from
            for (const std::string &a : pure_args) {
                root_dim[a] = a;
            }
            for (SplitDirective &sp : st.splits) {
                auto it = root_dim.find(sp.old_var);
                if (it == root_dim.end() || sp.is_rvar) {
                    continue;  // fused or reduction var: leave as generated
                }
                const std::string root = it->second;
                root_dim[sp.outer_var] = root;
                root_dim[sp.inner_var] = root;
                if (!pinned_dims.count(root) &&
                    (sp.tail == TailStrategy::ShiftInwards || sp.tail == TailStrategy::Auto)) {
                    sp.tail = TailStrategy::RoundUp;
                }
            }
        }
    }
}

std::vector<int64_t> BoundsOracle::query_direct_box(
    const FuncGraphInfo &dag,
    const FuncNode &producer,
    const FuncNode &consumer,
    const std::vector<int64_t> &consumer_box_extents,
    const std::map<std::string, int64_t> *fixed_rvar_extents,
    bool *matched_out) {
    return compute_direct_producer_box_extents(
        dag, producer, consumer, consumer_box_extents, fixed_rvar_extents, matched_out);
}

std::vector<int64_t> BoundsOracle::query_exact_box(
    const FuncGraphInfo &dag,
    const FuncNode &producer,
    const FuncNode &consumer,
    const std::vector<int64_t> &consumer_box_extents,
    const std::map<std::string, int64_t> *fixed_rvar_extents) {
    return compute_exact_producer_box_extents(
        dag, producer, consumer, consumer_box_extents, fixed_rvar_extents);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
