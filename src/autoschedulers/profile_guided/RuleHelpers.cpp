#include "RuleHelpers.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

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
    if (node.func.get_contents().defined()) {
        return node.func.can_be_inlined();
    }
    return node.stages.size() == 1 &&
           node.stages[0].is_pure &&
           node.stages[0].rvars.empty();
}

bool is_pure_undef_stage(const FuncNode &node, int stage_index) {
    if (stage_index != 0 || !node.func.get_contents().defined() || !node.func.has_pure_definition()) {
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
    if (node.func.get_contents().defined()) {
        int n = node.func.has_pure_definition() ? 1 : 0;
        n += static_cast<int>(node.func.updates().size());
        return n;
    }
    return static_cast<int>(node.stages.size());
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

StageDimsInfo extract_stage_dims(const FuncNode &node, const TraceReport *trace, int stage_index) {
    StageDimsInfo info;
    const StageAnalysis *sa = find_stage_analysis(node, stage_index);
    const FuncTraceSummary *ts = find_trace_summary(trace, node.name);

    auto lookup_pure_bound = [&](const std::string &var_name, int fallback_pos) -> DimBound {
        if (sa) {
            for (const DimBound &db : sa->pure_dims) {
                if (db.var == var_name) {
                    return db;
                }
            }
        }
        for (size_t i = 0; i < node.root_bounds.size(); ++i) {
            if (node.root_bounds[i].var == var_name) {
                DimBound db = node.root_bounds[i];
                if (ts && i < ts->observed_extent.size() && ts->observed_extent[i] > 0 && db.extent_est <= 0) {
                    db.extent_est = ts->observed_extent[i];
                }
                return db;
            }
        }
        DimBound db;
        db.var = var_name;
        db.extent_est = 64;
        if (ts && fallback_pos >= 0 && fallback_pos < static_cast<int>(ts->observed_extent.size()) &&
            ts->observed_extent[fallback_pos] > 0) {
            db.extent_est = ts->observed_extent[fallback_pos];
        }
        return db;
    };

    auto lookup_rvar_bound = [&](const std::string &var_name) -> DimBound {
        if (sa) {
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
    };

    if (node.func.get_contents().defined()) {
        const Definition *def = nullptr;
        if (stage_index == 0 && node.func.has_pure_definition()) {
            def = &node.func.definition();
        } else if (stage_index >= 1 && stage_index - 1 < static_cast<int>(node.func.updates().size())) {
            def = &node.func.update(stage_index - 1);
        }
        if (def) {
            std::map<std::string, std::optional<int64_t>> rvar_const_extents;
            for (const ReductionVariable &rv : def->schedule().rvars()) {
                rvar_const_extents[rv.var] = as_const_int(rv.extent);
            }
            int pure_idx = 0;
            for (const Dim &d : def->schedule().dims()) {
                if (d.var == Var::outermost().name()) {
                    continue;
                }
                if (d.is_rvar()) {
                    DimBound db = lookup_rvar_bound(d.var);
                    db.var = d.var;
                    db.is_rvar = true;
                    auto it = rvar_const_extents.find(d.var);
                    if (it != rvar_const_extents.end() && it->second.has_value()) {
                        db.is_constant = true;
                        db.extent_est = (std::max)(int64_t{1}, *it->second);
                    } else {
                        // Never trust estimated constness if the IR RVar extent is symbolic.
                        db.is_constant = false;
                    }
                    info.rvars.push_back(db);
                } else {
                    DimBound db = lookup_pure_bound(d.var, pure_idx++);
                    db.var = d.var;
                    db.is_rvar = false;
                    // Unsplit pure vars on unscheduled Functions do not have bound() applied.
                    db.is_constant = false;
                    info.pure_dims.push_back(db);
                }
            }
            return info;
        }
    }

    if (sa) {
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
    if (stage_index >= 1 || is_rvar || target.has_gpu_feature()) {
        return TailStrategy::GuardWithIf;
    }
    if (outer_is_parallel && target.has_feature(Target::TSAN)) {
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

    if (node.func.get_contents().defined()) {
        int u = stage_index - 1;
        if (u >= 0 && u < static_cast<int>(node.func.updates().size())) {
            const Definition &def = node.func.update(u);
            if (!def.values().empty()) {
                AssociativeOp op = prove_associativity(node.func.name(), def.args(), def.values());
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
                for (const Expr &arg : def.args()) {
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
        }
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

bool is_pure_input_boundary_wrapper(const DAGInfo &dag,
                                    const FuncNode &node,
                                    int64_t alu_ops,
                                    int max_ops) {
    if (!can_inline_func(node) || alu_ops > max_ops) {
        return false;
    }
    if (node.producers.empty() && node.estimated_root_points > 256) {
        return true;
    }
    if (node.producers.size() == 1) {
        const FuncNode *p = dag.find_node(node.producers[0]);
        if (p && p->is_wrapper && p->producers.empty()) {
            return true;
        }
    }
    return false;
}

bool all_outgoing_edges_pointwise(const DAGInfo &dag, const FuncNode &producer) {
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

bool any_outgoing_edge_has_gather(const DAGInfo &dag, const FuncNode &producer) {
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

int64_t max_outgoing_stencil_span(const DAGInfo &dag, const FuncNode &producer, int dim_index) {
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

SimulatedStage simulate_stage_loops(const FuncNode &node,
                                    const TraceReport *trace,
                                    const StageScheduleSpec &spec) {
    SimulatedStage result;
    StageDimsInfo dims_info = extract_stage_dims(node, trace, spec.stage_index);

    std::vector<SimulatedLoop> loops;
    // Initial Halide stage order: pure dims first, then rvars (innermost to outermost).
    if (node.func.get_contents().defined()) {
        const Definition *def = nullptr;
        if (spec.stage_index == 0 && node.func.has_pure_definition()) {
            def = &node.func.definition();
        } else if (spec.stage_index >= 1 &&
                   spec.stage_index - 1 < static_cast<int>(node.func.updates().size())) {
            def = &node.func.update(spec.stage_index - 1);
        }
        if (def) {
            int rvar_ord = 0;
            size_t p_idx = 0;
            size_t r_idx = 0;
            for (const Dim &d : def->schedule().dims()) {
                if (d.var == Var::outermost().name()) {
                    continue;
                }
                SimulatedLoop sl;
                sl.var = d.var;
                sl.is_rvar = d.is_rvar();
                if (sl.is_rvar) {
                    sl.rvar_ordinal = rvar_ord++;
                    if (r_idx < dims_info.rvars.size()) {
                        sl.constant_extent = dims_info.rvars[r_idx++].is_constant;
                    }
                } else {
                    if (p_idx < dims_info.pure_dims.size()) {
                        sl.constant_extent = dims_info.pure_dims[p_idx++].is_constant;
                    }
                }
                loops.push_back(sl);
            }
        }
    }

    if (loops.empty() && (!dims_info.pure_dims.empty() || !dims_info.rvars.empty())) {
        for (const DimBound &db : dims_info.pure_dims) {
            SimulatedLoop sl;
            sl.var = db.var;
            sl.is_rvar = false;
            sl.constant_extent = db.is_constant;
            loops.push_back(sl);
        }
        int rvar_ord = 0;
        for (const DimBound &db : dims_info.rvars) {
            SimulatedLoop sl;
            sl.var = db.var;
            sl.is_rvar = true;
            sl.constant_extent = db.is_constant;
            sl.rvar_ordinal = rvar_ord++;
            loops.push_back(sl);
        }
    }

    if (spec.rfactor.enabled) {
        if (spec.stage_index < 1 || spec.rfactor.factor < 2 || spec.rfactor.rvar_name.empty()) {
            result.valid = false;
            return result;
        }
        bool found_rf = false;
        for (const SimulatedLoop &sl : loops) {
            if (sl.var == spec.rfactor.rvar_name && sl.is_rvar) {
                found_rf = true;
                break;
            }
        }
        if (!found_rf) {
            result.valid = false;
            return result;
        }
    }

    // 1. Apply splits.
    for (const SplitDirective &sp : spec.splits) {
        if (sp.factor < 2 || sp.outer_var.empty() || sp.inner_var.empty() ||
            sp.outer_var == sp.inner_var) {
            result.valid = false;
            return result;
        }
        if (spec.rfactor.enabled && sp.old_var == spec.rfactor.rvar_name) {
            result.valid = false;
            return result;
        }
        if ((spec.stage_index >= 1 || sp.is_rvar) && sp.tail != TailStrategy::GuardWithIf) {
            result.valid = false;
            return result;
        }
        if (node.is_output && sp.tail == TailStrategy::RoundUp) {
            result.valid = false;
            return result;
        }

        int pos = -1;
        for (int i = 0; i < static_cast<int>(loops.size()); ++i) {
            if (loops[i].var == sp.old_var) {
                pos = i;
                break;
            }
        }
        if (pos < 0 || loops[pos].is_rvar != sp.is_rvar) {
            result.valid = false;
            return result;
        }
        for (int i = 0; i < static_cast<int>(loops.size()); ++i) {
            if (i != pos && (loops[i].var == sp.outer_var || loops[i].var == sp.inner_var)) {
                result.valid = false;
                return result;
            }
        }

        SimulatedLoop orig = loops[pos];
        SimulatedLoop inner_l = orig;
        inner_l.var = sp.inner_var;
        inner_l.constant_extent = true;

        SimulatedLoop outer_l = orig;
        outer_l.var = sp.outer_var;
        outer_l.constant_extent = orig.constant_extent;

        loops[pos] = inner_l;
        loops.insert(loops.begin() + pos + 1, outer_l);
    }

    // 2. Apply reorder_vars (innermost to outermost).
    if (!spec.reorder_vars.empty()) {
        std::vector<size_t> idx(spec.reorder_vars.size());
        for (size_t i = 0; i < spec.reorder_vars.size(); ++i) {
            if (spec.rfactor.enabled && spec.reorder_vars[i] == spec.rfactor.rvar_name) {
                result.valid = false;
                return result;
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
                result.valid = false;
                return result;
            }
            for (size_t k = 0; k < i; ++k) {
                if (idx[k] == idx[i]) {
                    result.valid = false;
                    return result;
                }
            }
        }

        std::vector<SimulatedLoop> old_loops = loops;
        std::vector<size_t> sorted = idx;
        std::sort(sorted.begin(), sorted.end());
        for (size_t i = 0; i < spec.reorder_vars.size(); ++i) {
            loops[sorted[i]] = old_loops[idx[i]];
        }

        // Verify relative order of distinct RVars is preserved unless associative & commutative.
        AssocCheckInfo assoc = check_update_associativity(node, spec.stage_index);
        if (!(assoc.associative && assoc.commutative)) {
            int prev_ord = -1;
            for (const SimulatedLoop &sl : loops) {
                if (sl.is_rvar && sl.rvar_ordinal >= 0) {
                    if (sl.rvar_ordinal < prev_ord) {
                        result.valid = false;
                        return result;
                    }
                    prev_ord = sl.rvar_ordinal;
                }
            }
        }
    }

    // 3. Apply fuses.
    for (const FuseDirective &fz : spec.fuses) {
        if (fz.var1.empty() || fz.var2.empty() || fz.fused_var.empty() || fz.var1 == fz.var2) {
            result.valid = false;
            return result;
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
        if (p1 < 0 || p2 < 0 || loops[p1].is_rvar || loops[p2].is_rvar) {
            result.valid = false;
            return result;
        }
        for (int i = 0; i < static_cast<int>(loops.size()); ++i) {
            if (i != p1 && i != p2 && loops[i].var == fz.fused_var) {
                result.valid = false;
                return result;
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
            loops.insert(loops.begin() + new_p1 + 1, outer_copy);
            p1 = new_p1;
            p2 = new_p1 + 1;
        }
        loops[p1].var = fz.fused_var;
        loops[p1].constant_extent = loops[p1].constant_extent && loops[p2].constant_extent;
        loops.erase(loops.begin() + p2);
    }

    // 4. Apply bindings.
    for (const LoopBinding &lb : spec.bindings) {
        if (spec.rfactor.enabled && lb.var == spec.rfactor.rvar_name) {
            result.valid = false;
            return result;
        }
        int pos = -1;
        for (int i = 0; i < static_cast<int>(loops.size()); ++i) {
            if (loops[i].var == lb.var) {
                pos = i;
                break;
            }
        }
        if (pos < 0 || loops[pos].is_rvar != lb.is_rvar) {
            result.valid = false;
            return result;
        }
        if ((lb.annotation == LoopAnnotation::Vectorize || lb.annotation == LoopAnnotation::Unroll) &&
            !loops[pos].constant_extent) {
            result.valid = false;
            return result;
        }
        if (lb.is_rvar && lb.annotation != LoopAnnotation::Serial && lb.annotation != LoopAnnotation::Unroll) {
            if (!spec.use_atomic && !spec.allow_race_conditions) {
                result.valid = false;
                return result;
            }
            AssocCheckInfo assoc = check_update_associativity(node, spec.stage_index);
            if (spec.use_atomic && (!assoc.associative || !assoc.commutative || assoc.lhs_self_referential)) {
                result.valid = false;
                return result;
            }
        }
        loops[pos].annotation = lb.annotation;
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
std::vector<std::pair<int, int>> collect_effective_read_sites(const DAGInfo &dag,
                                                              const ScheduleTree &tree,
                                                              int func_idx) {
    std::vector<std::pair<int, int>> sites;
    std::set<std::pair<int, int>> seen_sites;
    std::set<int> visited_inlined;

    const std::string &orig_name = dag.nodes[func_idx].name;
    std::vector<int> worklist = {func_idx};

    while (!worklist.empty()) {
        int cur_idx = worklist.back();
        worklist.pop_back();
        const FuncNode &cur_node = dag.nodes[cur_idx];

        for (const std::string &cons_name : cur_node.consumers) {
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

const Subgraph *resolve_subgraph(const DAGInfo &dag, int subgraph_id, Subgraph *fallback_storage) {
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

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
