#include "RuleHelpers.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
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
            for (const ReductionVariable &rv : def->schedule().rvars()) {
                DimBound db = lookup_rvar_bound(rv.var);
                db.var = rv.var;
                db.is_rvar = true;
                std::optional<int64_t> cext = as_const_int(rv.extent);
                if (cext.has_value()) {
                    db.is_constant = true;
                    db.extent_est = (std::max)(int64_t{1}, *cext);
                } else {
                    // Never trust estimated constness if the IR RVar extent is symbolic.
                    db.is_constant = false;
                }
                info.rvars.push_back(db);
            }
            const auto &f_args = node.func.args();
            int pure_idx = 0;
            if (stage_index == 0) {
                for (const std::string &arg_name : f_args) {
                    DimBound db = lookup_pure_bound(arg_name, pure_idx++);
                    db.var = arg_name;
                    db.is_rvar = false;
                    db.is_constant = false;
                    info.pure_dims.push_back(db);
                }
            } else {
                const auto &upd_args = def->args();
                for (size_t ai = 0; ai < upd_args.size() && ai < f_args.size(); ++ai) {
                    const Variable *v = upd_args[ai].as<Variable>();
                    if (v && !v->param.defined() && !v->reduction_domain.defined() &&
                        v->name == f_args[ai]) {
                        DimBound db = lookup_pure_bound(v->name, pure_idx++);
                        db.var = v->name;
                        db.is_rvar = false;
                        db.is_constant = false;
                        info.pure_dims.push_back(db);
                    }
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
    // Initial unsplit Halide stage order (Function.cpp): rvars innermost, then pure dims outermost.
    {
        int rvar_ord = 0;
        for (const DimBound &db : dims_info.rvars) {
            SimulatedLoop sl;
            sl.var = db.var;
            sl.is_rvar = true;
            sl.constant_extent = db.is_constant;
            sl.rvar_ordinal = rvar_ord++;
            loops.push_back(sl);
        }
        for (const DimBound &db : dims_info.pure_dims) {
            SimulatedLoop sl;
            sl.var = db.var;
            sl.is_rvar = false;
            sl.constant_extent = db.is_constant;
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
        if ((spec.stage_index >= 1 || sp.is_rvar) &&
            sp.tail != TailStrategy::GuardWithIf && sp.tail != TailStrategy::Auto) {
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

    auto apply_sim_reorder = [&]() -> bool {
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

        // Verify relative order of distinct RVars is preserved unless associative & commutative.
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
    };

    auto apply_sim_fuses = [&]() -> bool {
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
                loops.insert(loops.begin() + new_p1 + 1, outer_copy);
                p1 = new_p1;
                p2 = new_p1 + 1;
            }
            loops[p1].var = fz.fused_var;
            loops[p1].constant_extent = loops[p1].constant_extent && loops[p2].constant_extent;
            loops.erase(loops.begin() + p2);
        }
        return true;
    };

    // Determine whether `reorder_vars` uses pre-fuse names (`var1`/`var2`) or post-fuse names (`fused_var`).
    bool reorder_before_fuse = true;
    if (!spec.fuses.empty() && !spec.reorder_vars.empty()) {
        for (const std::string &rv : spec.reorder_vars) {
            bool in_loops = false;
            for (const SimulatedLoop &sl : loops) {
                if (sl.var == rv) {
                    in_loops = true;
                    break;
                }
            }
            if (!in_loops) {
                for (const FuseDirective &fu : spec.fuses) {
                    if (fu.fused_var == rv) {
                        reorder_before_fuse = false;
                        break;
                    }
                }
            }
        }
    }

    if (reorder_before_fuse) {
        if (!apply_sim_reorder() || !apply_sim_fuses()) {
            result.valid = false;
            return result;
        }
    } else {
        if (!apply_sim_fuses() || !apply_sim_reorder()) {
            result.valid = false;
            return result;
        }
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
    const int b_l1 = clamp_int(static_cast<int>((l1_b * 3 / 4) / (n_buf * stride_b)), 1, max_ext);
    const int b_l2 = clamp_int(static_cast<int>((l2_per_thread * 3 / 4) / (n_buf * stride_b)), 1, max_ext);
    const int b_page = clamp_int(static_cast<int>(page_b / stride_b), 1, max_ext);
    anchors.push_back(b_page);
    anchors.push_back(b_l1);
    anchors.push_back(b_l2);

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

std::vector<int64_t> compute_direct_producer_box_extents(const DAGInfo &dag,
                                                         const FuncNode &producer,
                                                         const FuncNode &consumer,
                                                         const std::vector<int64_t> &consumer_box_extents,
                                                         bool *matched_out) {
    if (matched_out) {
        *matched_out = false;
    }
    const size_t p_dims = producer.root_bounds.size();
    std::vector<int64_t> result(p_dims, 1);
    for (size_t d = 0; d < p_dims; ++d) {
        result[d] = (std::max)(int64_t{1}, producer.root_bounds[d].extent_est);
    }
    if (p_dims == 0) {
        return result;
    }

    // Check which producer dimensions are pinned to full extent by non-identity update LHS args
    // (e.g., `blur(x, ry, c)` pins dim 1 to full RDom extent; `f(x, y, z, i, j)` pins dims 3..4).
    std::vector<bool> pinned_by_update_lhs(p_dims, false);
    if (producer.func.get_contents().defined() && !producer.func.updates().empty()) {
        const auto &p_args = producer.func.args();
        for (const Definition &upd : producer.func.updates()) {
            for (size_t d = 0; d < p_dims && d < upd.args().size(); ++d) {
                const Variable *v = upd.args()[d].as<Variable>();
                if (!v || v->reduction_domain.defined() || v->param.defined() ||
                    d >= p_args.size() || v->name != p_args[d]) {
                    pinned_by_update_lhs[d] = true;
                }
            }
        }
    }

    // Use Halide's exact `Internal::box_required` when consumer IR is available.
    if (consumer.func.get_contents().defined() && !is_extern_func(consumer)) {
        Scope<Interval> scope;
        // Bind pipeline parameters / buffer extents in scope.
        for (const Argument &arg : dag.inferred_args) {
            if (!arg.is_buffer() && arg.argument_estimates.scalar_estimate.defined()) {
                if (auto sv = as_const_int(simplify(arg.argument_estimates.scalar_estimate))) {
                    Expr e = Int(32).can_represent(*sv) ? Expr(static_cast<int32_t>(*sv)) : Expr();
                    if (e.defined()) {
                        scope.push(arg.name, Interval(e, e));
                    }
                }
            } else if (arg.is_buffer()) {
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
        }

        // Bind consumer pure variables at interior steady-state intervals of width `consumer_box_extents[d]`.
        for (size_t cd = 0; cd < consumer.root_bounds.size(); ++cd) {
            const DimBound &cdb = consumer.root_bounds[cd];
            int64_t ext = (cd < consumer_box_extents.size() && consumer_box_extents[cd] > 0) ?
                              (std::min)(cdb.extent_est, consumer_box_extents[cd]) :
                              cdb.extent_est;
            ext = (std::max)(int64_t{1}, ext);
            int64_t slack = (std::max)(int64_t{0}, cdb.extent_est - ext);
            int64_t lo = cdb.min_est + slack / 2;
            int64_t hi = lo + ext - 1;
            lo = std::clamp<int64_t>(lo, -100000000, 100000000);
            hi = std::clamp<int64_t>(hi, lo, 100000000);
            scope.push(cdb.var, Interval(Expr(static_cast<int32_t>(lo)),
                                         Expr(static_cast<int32_t>(hi))));
        }

        Box merged;
        auto accum_def = [&](const Definition &def) {
            if (!def.defined()) {
                return;
            }
            Scope<Interval> st_scope;
            st_scope.set_containing_scope(&scope);
            for (const ReductionVariable &rv : def.schedule().rvars()) {
                int64_t rmin = eval_box_expr_i64(rv.min, st_scope, false).value_or(0);
                int64_t rext = (std::max)(int64_t{1}, eval_box_expr_i64(rv.extent, st_scope, true).value_or(16));
                rmin = std::clamp<int64_t>(rmin, -100000000, 100000000);
                int64_t rmax = std::clamp<int64_t>(rmin + rext - 1, rmin, 100000000);
                st_scope.push(rv.var, Interval(Expr(static_cast<int32_t>(rmin)),
                                               Expr(static_cast<int32_t>(rmax))));
            }
            for (const Expr &v : def.values()) {
                if (v.defined()) {
                    merge_boxes(merged, box_required(v, producer.name, st_scope));
                }
            }
            for (const Expr &a : def.args()) {
                if (a.defined()) {
                    merge_boxes(merged, box_required(a, producer.name, st_scope));
                }
            }
            if (def.predicate().defined()) {
                merge_boxes(merged, box_required(def.predicate(), producer.name, st_scope));
            }
        };

        accum_def(consumer.func.definition());
        for (const Definition &upd : consumer.func.updates()) {
            accum_def(upd);
        }

        if (merged.size() == p_dims) {
            bool all_evaluated = true;
            std::vector<int64_t> exact_ext(p_dims, 1);
            for (size_t d = 0; d < p_dims; ++d) {
                if (pinned_by_update_lhs[d]) {
                    exact_ext[d] = (std::max)(int64_t{1}, producer.root_bounds[d].extent_est);
                    continue;
                }
                auto bmin = eval_box_expr_i64(merged[d].min, scope, false);
                auto bmax = eval_box_expr_i64(merged[d].max, scope, true);
                if (bmin && bmax && *bmax >= *bmin) {
                    int64_t span = *bmax - *bmin + 1;
                    exact_ext[d] = std::clamp<int64_t>(
                        span, 1, (std::max)(int64_t{1}, producer.root_bounds[d].extent_est));
                } else {
                    all_evaluated = false;
                    break;
                }
            }
            if (all_evaluated) {
                if (matched_out) {
                    *matched_out = true;
                }
                return exact_ext;
            }
        }
    }

    // Algebraic affine fallback using rational Jacobian (scale_num / scale_den) + stencil_span_per_dim.
    for (const EdgeFootprint &ef : consumer.incoming_edges) {
        if (ef.producer_name != producer.name) {
            continue;
        }
        if (matched_out) {
            *matched_out = true;
        }
        if (ef.has_data_dependent_gather) {
            return result;
        }
        for (size_t d = 0; d < p_dims; ++d) {
            if (pinned_by_update_lhs[d]) {
                continue;
            }
            int64_t c_ext = (d < consumer_box_extents.size() && consumer_box_extents[d] > 0) ?
                                consumer_box_extents[d] :
                                (d < consumer.root_bounds.size() ? consumer.root_bounds[d].extent_est : 1);
            int64_t num = (d < 2) ? (std::max)(1, ef.scale_num) : 1;
            int64_t den = (d < 2) ? (std::max)(1, ef.scale_den) : 1;
            int64_t scaled = (c_ext * num + den - 1) / den;
            int64_t halo = (d < ef.stencil_span_per_dim.size() && ef.stencil_span_per_dim[d] > 1) ?
                               (ef.stencil_span_per_dim[d] - 1) :
                               0;
            result[d] = std::clamp<int64_t>(
                scaled + halo, 1, (std::max)(int64_t{1}, producer.root_bounds[d].extent_est));
        }
        break;
    }
    return result;
}

}  // namespace

std::vector<int64_t> compute_exact_producer_box_extents(const DAGInfo &dag,
                                                        const FuncNode &producer,
                                                        const FuncNode &consumer,
                                                        const std::vector<int64_t> &consumer_box_extents) {
    bool direct_matched = false;
    std::vector<int64_t> direct_res = compute_direct_producer_box_extents(
        dag, producer, consumer, consumer_box_extents, &direct_matched);
    if (direct_matched) {
        return direct_res;
    }

    // Transitive propagation across inlined intermediate stages (`producer -> ... -> consumer`)
    // in reverse topological order over `[producer.topo_index .. consumer.topo_index]`.
    const int p_idx = producer.topo_index;
    const int c_idx = consumer.topo_index;
    const int n_nodes = static_cast<int>(dag.nodes.size());
    if (p_idx >= 0 && c_idx > p_idx && c_idx < n_nodes) {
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
            for (const std::string &u_name : v_node.producers) {
                const FuncNode *u_node = dag.find_node(u_name);
                if (!u_node || u_node->topo_index < p_idx || u_node->topo_index >= v) {
                    continue;
                }
                bool edge_ok = false;
                std::vector<int64_t> u_box = compute_direct_producer_box_extents(
                    dag, *u_node, v_node, boxes[v_slot], &edge_ok);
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
            return boxes[0];
        }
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

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
