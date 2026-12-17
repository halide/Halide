#include "schedule/Simulation.h"

#include "analysis/Dataflow.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cmath>
#include <set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Builds the initial unsplit stage loop nest (RVars innermost, pure dims outermost, matching
// Halide's `Function.cpp` default) and validates any `spec.rfactor` target RVar.
// Populates `loops`; returns false if `spec.rfactor` is invalid.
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
// Mutates `loops` in place; returns false if illegal.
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

        const int64_t prev_step = (std::max)(int64_t{1}, loops[pos].step_extent);
        const int64_t prev_total = (std::max)(int64_t{1}, loops[pos].total_extent_est);
        const int64_t f_i64 = effective_split_factor_est(sp, prev_total);

        SimulatedLoop outer_l = loops[pos];
        outer_l.var = sp.outer_var;
        outer_l.step_extent = (std::min)(int64_t{1} << 28, prev_step * f_i64);
        outer_l.total_extent_est = (prev_total + f_i64 - 1) / f_i64;

        loops[pos].var = sp.inner_var;
        loops[pos].constant_extent = (sp.symbolic_kind == SymbolicSplitKind::Constant);
        loops[pos].total_extent_est = f_i64;
        loops.insert(loops.begin() + pos + 1, std::move(outer_l));
    }
    return true;
}

// Permutes the subset of `loops` named in `spec.reorder_vars` into innermost-to-outermost
// order, verifying uniqueness, rfactor exclusion, and RVar ordering on non-commutative updates.
// Mutates `loops` in place; returns false if illegal.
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
// Mutates `loops` in place; returns false if illegal.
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
// Mutates `loops` annotations; returns false if illegal.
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

int64_t effective_split_factor_est(const SplitDirective &sp, int64_t parent_extent_est) {
    const int64_t base = (std::max)(int64_t{1}, static_cast<int64_t>(sp.factor));
    if (sp.symbolic_kind == SymbolicSplitKind::WaveBalanced && sp.target_tasks >= 1) {
        const int64_t eff_min = (std::max<int64_t>)(sp.target_tasks, sp.min_work_units);
        if (parent_extent_est >= eff_min && (parent_extent_est % sp.target_tasks) == 0) {
            return (std::max)(int64_t{1}, parent_extent_est / sp.target_tasks);
        }
    }
    return base;
}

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
        for (const StagingSpec &vn : tree.funcs[func_idx].stagings) {
            if (vn.kind == StagingKind::SplitCone) {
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

namespace {

// Fallback tier budgets when `HardwareModel` has no matching tier.
constexpr uint64_t kDefaultGpuSharedBudget = 24576;
constexpr uint64_t kDefaultL1Budget = 24576;
constexpr uint64_t kDefaultL2Budget = 524288;
// A sliding-window producer recomputes only its warm-up rows per store site.
constexpr double kSlidingWindowEvalMultiplier = 1.05;
constexpr double kMaxNestedEvalMultiplier = 16.0;
// Realized AST ops (own + inlined) compiled before the compile-time penalty applies.
constexpr int64_t kFreeAstOps = 64;

int resolve_root_owner(const FuncGraphInfo &dag, const ScheduleTree &tree, int idx) {
    int cur = idx;
    for (int hop = 0; hop < 32 && cur >= 0 && cur < static_cast<int>(tree.funcs.size()); ++hop) {
        const FuncScheduleSpec &sp = tree.funcs[static_cast<size_t>(cur)];
        if (sp.placement == PlacementKind::ComputeRoot || dag.nodes[static_cast<size_t>(cur)].is_output) {
            return cur;
        }
        if (sp.placement == PlacementKind::ComputeInline || sp.compute_at_func.empty()) {
            return -1;
        }
        const FuncNode *hn = dag.find_node(sp.compute_at_func);
        if (hn == nullptr || hn->topo_index == cur) {
            return -1;
        }
        cur = hn->topo_index;
    }
    return -1;
}

uint64_t estimate_parallel_task_trips(const FuncNode &node,
                                      const TraceReport *trace,
                                      const FuncScheduleSpec &spec,
                                      bool is_gpu) {
    if (spec.stages.empty()) {
        return 1;
    }
    const SimulatedStage sim = simulate_stage_loops(node, trace, spec.stages[0]);
    if (!sim.valid) {
        return 1;
    }
    uint64_t trips = 1;
    for (const SimulatedLoop &sl : sim.inner_to_outer) {
        if (is_gpu ? (sl.annotation == LoopAnnotation::GPUBlock) :
                     (sl.annotation == LoopAnnotation::Parallel)) {
            trips = saturating_mul_u64_half_max(trips, static_cast<uint64_t>(std::max<int64_t>(1, sl.total_extent_est)));
        }
    }
    return std::max<uint64_t>(1, trips);
}

}  // namespace

std::optional<LoopFootprint> compute_loop_footprint(const FuncNode &node,
                                                    const TraceReport *trace,
                                                    const StageScheduleSpec &st,
                                                    const std::string &at_var) {
    const SimulatedStage sim = simulate_stage_loops(node, trace, st);
    if (!sim.valid) {
        return std::nullopt;
    }
    int at_pos = -1;
    for (int k = 0; k < static_cast<int>(sim.inner_to_outer.size()); ++k) {
        if (sim.inner_to_outer[k].var == at_var) {
            at_pos = k;
            break;
        }
    }
    if (at_pos < 0) {
        return std::nullopt;
    }

    std::map<std::string, std::vector<std::pair<std::string, int64_t>>> comps;
    std::map<std::string, int64_t> cur_ext;
    const StageDimsInfo dims = extract_stage_dims(node, trace, st.stage_index);
    for (const DimBound &d : dims.pure_dims) {
        comps[d.var] = {{d.var, 1}};
        cur_ext[d.var] = (std::max)(int64_t{1}, d.extent_est);
    }
    for (const DimBound &d : dims.rvars) {
        comps[d.var] = {{d.var, 1}};
        cur_ext[d.var] = (std::max)(int64_t{1}, d.extent_est);
    }
    for (const SplitDirective &sp : st.splits) {
        auto it = comps.find(sp.old_var);
        if (it == comps.end() || it->second.size() != 1) {
            return std::nullopt;
        }
        const auto [root, step] = it->second[0];
        const int64_t parent_ext = cur_ext.count(sp.old_var) ? cur_ext[sp.old_var] : int64_t{1};
        const int64_t eff_factor = effective_split_factor_est(sp, parent_ext);
        comps[sp.inner_var] = {{root, step}};
        comps[sp.outer_var] = {{root, step * eff_factor}};
        cur_ext[sp.inner_var] = eff_factor;
        cur_ext[sp.outer_var] = (parent_ext + eff_factor - 1) / eff_factor;
    }
    for (const FuseDirective &fz : st.fuses) {
        auto a = comps.find(fz.var1);
        auto b = comps.find(fz.var2);
        if (a == comps.end() || b == comps.end()) {
            return std::nullopt;
        }
        std::vector<std::pair<std::string, int64_t>> merged = a->second;
        merged.insert(merged.end(), b->second.begin(), b->second.end());
        comps[fz.fused_var] = std::move(merged);
    }

    std::map<std::string, int64_t> fixed_step;
    for (int k = at_pos; k < static_cast<int>(sim.inner_to_outer.size()); ++k) {
        auto it = comps.find(sim.inner_to_outer[k].var);
        if (it == comps.end()) {
            return std::nullopt;
        }
        for (const auto &[root, step] : it->second) {
            auto [fit, inserted] = fixed_step.emplace(root, step);
            if (!inserted) {
                fit->second = std::min(fit->second, step);
            }
        }
    }

    LoopFootprint fp;
    fp.pure_box.resize(node.root_bounds.size());
    for (size_t d = 0; d < node.root_bounds.size(); ++d) {
        const int64_t full = std::max<int64_t>(1, node.root_bounds[d].extent_est);
        auto it = fixed_step.find(node.root_bounds[d].var);
        fp.pure_box[d] = (it != fixed_step.end()) ? std::min(full, it->second) : full;
    }
    for (const DimBound &r : dims.rvars) {
        if (auto it = fixed_step.find(r.var); it != fixed_step.end()) {
            fp.rvar_slices[r.var] = it->second;
        }
    }
    return fp;
}

const StageScheduleSpec *find_stage_spec(const FuncScheduleSpec &spec, int stage_index) {
    for (const StageScheduleSpec &st : spec.stages) {
        if (st.stage_index == stage_index) {
            return &st;
        }
    }
    return nullptr;
}

StageScheduleSpec *find_stage_spec(FuncScheduleSpec &spec, int stage_index) {
    for (StageScheduleSpec &st : spec.stages) {
        if (st.stage_index == stage_index) {
            return &st;
        }
    }
    return nullptr;
}

SimulatedStage simulate_func_stage(const FuncNode &node,
                                   const TraceReport *trace,
                                   const FuncScheduleSpec &spec,
                                   int stage_index) {
    if (const StageScheduleSpec *st = find_stage_spec(spec, stage_index)) {
        return simulate_stage_loops(node, trace, *st);
    }
    StageScheduleSpec default_stage;
    default_stage.stage_index = stage_index;
    return simulate_stage_loops(node, trace, default_stage);
}

std::vector<ScopeEntry> stage_scope_path(const FuncNode &node,
                                         const SimulatedStage &sim,
                                         const std::vector<ScopeEntry> &enclosing_prefix) {
    std::vector<ScopeEntry> path = enclosing_prefix;
    if (sim.valid) {
        for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
            const SimulatedLoop &sl = sim.inner_to_outer[k];
            path.push_back({node.name, sl.var, sl.annotation,
                            sl.is_rvar, sl.origin_rvar, sl.step_extent, sl.total_extent_est});
        }
    }
    return path;
}

std::vector<std::vector<ScopeEntry>> build_stage_scope_paths(const FuncNode &node,
                                                             const FuncScheduleSpec &spec,
                                                             const TraceReport *trace,
                                                             const std::vector<ScopeEntry> &enclosing_prefix) {
    const int n_st = num_func_stages(node);
    std::vector<std::vector<ScopeEntry>> paths((std::max)(1, n_st), enclosing_prefix);
    for (int s = 0; s < n_st; ++s) {
        paths[s] = stage_scope_path(node, simulate_func_stage(node, trace, spec, s), enclosing_prefix);
    }
    return paths;
}

std::vector<int64_t> required_producer_box_at(const FuncGraphInfo &dag,
                                              const TraceReport *trace,
                                              const FuncNode &producer,
                                              const FuncNode &anchor,
                                              const FuncScheduleSpec &anchor_spec,
                                              const std::string &at_var) {
    std::vector<int64_t> required;
    for (const StageScheduleSpec &ast : anchor_spec.stages) {
        std::optional<LoopFootprint> fp = compute_loop_footprint(anchor, trace, ast, at_var);
        if (!fp.has_value()) {
            continue;
        }
        // When `anchor` is itself nested (`ComputeAt`) with `bound_extents` (e.g. a block-level
        // `MemoryType::Register` accumulator like `pw_conv` or `prod`), clamp its pure box to its
        // tile extents so downstream `bound_extent` checks and `cp.async` alignment reflect the
        // per-block slice rather than the full image.
        if ((anchor_spec.placement == PlacementKind::ComputeAt ||
             anchor_spec.placement == PlacementKind::StoreAtComputeAt) &&
            !anchor_spec.bound_extents.empty()) {
            for (size_t d = 0; d < anchor.root_bounds.size() && d < fp->pure_box.size(); ++d) {
                for (const BoundExtentSpec &be : anchor_spec.bound_extents) {
                    if (be.dim_var == anchor.root_bounds[d].var && be.extent >= 1) {
                        fp->pure_box[d] = (std::min)(fp->pure_box[d], static_cast<int64_t>(be.extent));
                        break;
                    }
                }
            }
        }
        std::vector<int64_t> box = compute_exact_producer_box_extents(
            dag, producer, anchor, fp->pure_box, &fp->rvar_slices);
        required.resize((std::max)(required.size(), box.size()), 0);
        for (size_t d = 0; d < box.size(); ++d) {
            required[d] = (std::max)(required[d], box[d]);
        }
    }
    return required;
}

void drop_uncovering_bounds(std::vector<BoundExtentSpec> &bounds,
                            const FuncNode &node,
                            const std::vector<int64_t> &required) {
    std::vector<BoundExtentSpec> kept;
    for (const BoundExtentSpec &be : bounds) {
        bool covers = true;
        for (size_t d = 0; d < node.root_bounds.size() && d < required.size(); ++d) {
            if (node.root_bounds[d].var == be.dim_var) {
                covers = (be.extent >= required[d]);
                break;
            }
        }
        if (covers) {
            kept.push_back(be);
        }
    }
    bounds = std::move(kept);
}

StageLoopMetadata compute_stage_loop_metadata(const FuncNode &node,
                                              const FuncScheduleSpec &spec,
                                              size_t stage_idx,
                                              bool root_extents_known) {
    StageLoopMetadata meta;
    const int stage_i = static_cast<int>(stage_idx);
    if (const StageAnalysis *sa = find_stage_analysis(node, stage_i)) {
        for (const auto &d : sa->pure_dims) {
            meta.est_extent[d.var] = static_cast<uint64_t>((std::max)(int64_t{1}, d.extent_est));
            meta.known_extent[d.var] = (stage_idx == 0 && root_extents_known) ? d.extent_est : 0;
            meta.origin_dim[d.var] = d.var;
        }
        for (const auto &r : sa->rvars) {
            meta.est_extent[r.var] = static_cast<uint64_t>((std::max)(int64_t{1}, r.extent_est));
            meta.known_extent[r.var] = 0;
            meta.origin_dim[r.var] = r.var;
        }
    }
    if (meta.est_extent.empty()) {
        for (const auto &d : node.root_bounds) {
            meta.est_extent[d.var] = static_cast<uint64_t>((std::max)(int64_t{1}, d.extent_est));
            meta.known_extent[d.var] = (stage_idx == 0 && root_extents_known) ? d.extent_est : 0;
            meta.origin_dim[d.var] = d.var;
        }
    }
    for (const BoundExtentSpec &be : spec.bound_extents) {
        if (!be.dim_var.empty() && be.extent > 0) {
            auto it = meta.est_extent.find(be.dim_var);
            if (it != meta.est_extent.end()) {
                it->second = be.storage_only ?
                                 (std::min)(it->second, static_cast<uint64_t>(be.extent)) :
                                 static_cast<uint64_t>(be.extent);
            }
        }
    }
    const StageScheduleSpec *ss_ptr = find_stage_spec(spec, stage_i);
    if (ss_ptr == nullptr) {
        return meta;
    }
    const StageScheduleSpec &ss = *ss_ptr;
    for (const SplitDirective &sp : ss.splits) {
        const auto eit = meta.est_extent.find(sp.old_var);
        const uint64_t parent_est =
            (eit != meta.est_extent.end()) ? eit->second : static_cast<uint64_t>((std::max)(1, sp.factor));
        const uint64_t factor = static_cast<uint64_t>(
            effective_split_factor_est(sp, static_cast<int64_t>((std::min<uint64_t>)(parent_est, uint64_t{1} << 60))));
        meta.est_extent[sp.inner_var] = factor;
        meta.est_extent[sp.outer_var] = (std::max)(uint64_t{1}, (parent_est + factor - 1ULL) / factor);

        const int64_t ke = meta.known_extent.count(sp.old_var) ? meta.known_extent[sp.old_var] : 0;
        const int64_t kf = static_cast<int64_t>(factor);
        meta.known_extent[sp.outer_var] = ke > 0 ? (ke + kf - 1) / kf : 0;
        meta.known_extent[sp.inner_var] = (sp.symbolic_kind == SymbolicSplitKind::Constant) ? kf : 0;

        const std::string orig =
            meta.origin_dim.count(sp.old_var) ? meta.origin_dim[sp.old_var] : sp.old_var;
        meta.origin_dim[sp.outer_var] = orig;
        meta.origin_dim[sp.inner_var] = orig;
    }
    for (const FuseDirective &fu : ss.fuses) {
        const uint64_t e1 = meta.est_extent.count(fu.var1) ? meta.est_extent[fu.var1] : 1ULL;
        const uint64_t e2 = meta.est_extent.count(fu.var2) ? meta.est_extent[fu.var2] : 1ULL;
        meta.est_extent[fu.fused_var] = saturating_mul_u64_half_max(e1, e2);

        const int64_t ka = meta.known_extent.count(fu.var1) ? meta.known_extent[fu.var1] : 0;
        const int64_t kb = meta.known_extent.count(fu.var2) ? meta.known_extent[fu.var2] : 0;
        meta.known_extent[fu.fused_var] = (ka > 0 && kb > 0) ? (ka * kb) : 0;

        const std::string oa = meta.origin_dim.count(fu.var1) ? meta.origin_dim[fu.var1] : fu.var1;
        const std::string ob = meta.origin_dim.count(fu.var2) ? meta.origin_dim[fu.var2] : fu.var2;
        meta.origin_dim[fu.fused_var] = (oa == ob) ? oa : (oa + "," + ob);
    }
    return meta;
}

int compute_gpu_shared_death_step(const FuncGraphInfo &dag,
                                  const ScheduleTree &tree,
                                  int root_host,
                                  int idx,
                                  const std::vector<std::pair<int, int>> &read_sites) {
    int death_step = idx;
    for (const auto &[c_idx, _] : read_sites) {
        int cur = c_idx;
        for (int hop = 0; hop < 16 && cur >= 0 && cur < static_cast<int>(tree.funcs.size()); ++hop) {
            if (cur == root_host) {
                break;
            }
            const FuncScheduleSpec &cs = tree.funcs[static_cast<size_t>(cur)];
            if (cs.placement != PlacementKind::ComputeAt &&
                cs.placement != PlacementKind::StoreAtComputeAt) {
                cur = root_host;
                break;
            }
            if (cs.compute_at_func == dag.nodes[root_host].name &&
                cs.memory_type == MemoryType::GPUShared) {
                break;
            }
            const FuncNode *hn = dag.find_node(cs.compute_at_func);
            if (hn == nullptr) {
                cur = root_host;
                break;
            }
            cur = hn->topo_index;
        }
        death_step = std::max(death_step, cur);
    }
    return death_step;
}

void SharedMemoryLivenessArena::reset(size_t num_funcs, uint64_t shared_budget_bytes) {
    budget_bytes = shared_budget_bytes;
    peak_per_root.assign(num_funcs, 0);
    live_steps_per_root.assign(num_funcs, {});
}

uint64_t SharedMemoryLivenessArena::peak_in_span(int root_host, int birth_step, int death_step) const {
    if (root_host < 0 || static_cast<size_t>(root_host) >= live_steps_per_root.size()) {
        return 0;
    }
    const auto &steps = live_steps_per_root[static_cast<size_t>(root_host)];
    if (steps.empty()) {
        return peak_per_root[static_cast<size_t>(root_host)];
    }
    const int n = static_cast<int>(steps.size());
    const int lo = std::clamp(std::min(birth_step, death_step), 0, n - 1);
    const int hi = std::clamp(std::max(birth_step, death_step), 0, n - 1);
    uint64_t peak = 0;
    for (int s = lo; s <= hi; ++s) {
        peak = std::max(peak, steps[static_cast<size_t>(s)]);
    }
    return peak;
}

bool SharedMemoryLivenessArena::can_fit(int root_host, int birth_step, int death_step, uint64_t add_bytes) const {
    const uint64_t aligned = (add_bytes + 15ULL) & ~uint64_t{15};
    return peak_in_span(root_host, birth_step, death_step) + aligned <= budget_bytes;
}

void SharedMemoryLivenessArena::reserve(int root_host, int birth_step, int death_step, uint64_t add_bytes) {
    if (root_host < 0 || static_cast<size_t>(root_host) >= peak_per_root.size()) {
        return;
    }
    const uint64_t aligned = (add_bytes + 15ULL) & ~uint64_t{15};
    auto &steps = live_steps_per_root[static_cast<size_t>(root_host)];
    if (steps.empty()) {
        steps.assign(peak_per_root.size(), 0);
    }
    const int n = static_cast<int>(steps.size());
    const int lo = std::clamp(std::min(birth_step, death_step), 0, n - 1);
    const int hi = std::clamp(std::max(birth_step, death_step), 0, n - 1);
    for (int s = lo; s <= hi; ++s) {
        steps[static_cast<size_t>(s)] += aligned;
        peak_per_root[static_cast<size_t>(root_host)] =
            std::max(peak_per_root[static_cast<size_t>(root_host)], steps[static_cast<size_t>(s)]);
    }
}

namespace {

// Memory-tier capacity budgets used to pick the bandwidth tier of each buffer.
struct TierBudgets {
    uint64_t gpu_shared = 0;
    uint64_t l1 = 0;
    uint64_t l2 = 0;
    uint64_t slc = 0;
};

// Records the first legality/capacity rejection reason in `diag`.
void note_reject(ScheduleSimulation &diag, const std::string &reason) {
    if (diag.reject_reason.empty()) {
        diag.reject_reason = reason;
    }
}

// Scope path from the root down to loop `(spec.compute_at_func, spec.compute_at_var)` in the first
// already-simulated anchor stage containing it. Returns false only if the anchor is a later Func
// in `diag` but none of its stages has that loop.
bool resolve_enclosing_prefix(const FuncGraphInfo &dag,
                              const ScheduleSimulation &diag,
                              const FuncScheduleSpec &spec,
                              int func_idx,
                              std::vector<ScopeEntry> *prefix) {
    prefix->clear();
    if ((spec.placement != PlacementKind::ComputeAt &&
         spec.placement != PlacementKind::StoreAtComputeAt) ||
        spec.compute_at_func.empty()) {
        return true;
    }
    const FuncNode *anchor = dag.find_node(spec.compute_at_func);
    if (anchor == nullptr || anchor->topo_index <= func_idx ||
        anchor->topo_index >= static_cast<int>(diag.funcs.size())) {
        return true;
    }
    for (const auto &p : diag.funcs[static_cast<size_t>(anchor->topo_index)].scope_paths) {
        auto vit = std::find_if(p.begin(), p.end(), [&](const ScopeEntry &se) {
            return se.func_name == anchor->name && se.var_name == spec.compute_at_var;
        });
        if (vit != p.end()) {
            prefix->assign(p.begin(), vit + 1);
            return true;
        }
    }
    return false;
}

// Sets `fs`'s compute/store box, their bytes, and evaluation multiplier for a Func nested at
// `(spec.compute_at_func, spec.compute_at_var)` of `anchor`, whose state in `diag` is final.
void nested_box_and_multiplier(const FuncGraphInfo &dag,
                               const TraceReport *trace,
                               const ScheduleTree &tree,
                               const ScheduleSimulation &diag,
                               const FuncNode &node,
                               const FuncScheduleSpec &spec,
                               const FuncNode &anchor,
                               EvaluatedFuncState &fs) {
    std::vector<int64_t> req_box = required_producer_box_at(
        dag, trace, node, anchor, tree.funcs[static_cast<size_t>(anchor.topo_index)], spec.compute_at_var);
    // Trip count of the compute site along the anchor's first stage.
    uint64_t site_trips = 1;
    const auto &anchor_paths = diag.funcs[static_cast<size_t>(anchor.topo_index)].scope_paths;
    if (!anchor_paths.empty()) {
        for (const ScopeEntry &se : anchor_paths.front()) {
            site_trips = saturating_mul_u64_half_max(site_trips, static_cast<uint64_t>(std::max<int64_t>(1, se.trip_count_est)));
            if (se.func_name == anchor.name && se.var_name == spec.compute_at_var) {
                break;
            }
        }
    }
    if (!req_box.empty()) {
        fs.compute_box = std::move(req_box);
    }
    fs.compute_box_bytes = compute_box_bytes(node, fs.compute_box);
    fs.store_box_bytes = fs.compute_box_bytes;
    if (spec.fold_storage.has_value() && spec.fold_storage->factor > 0 &&
        !fs.compute_box.empty()) {
        for (size_t d = 0; d < node.root_bounds.size() && d < fs.compute_box.size(); ++d) {
            if (node.root_bounds[d].var == spec.fold_storage->dim_var) {
                std::vector<int64_t> fbox = fs.compute_box;
                fbox[d] = spec.fold_storage->factor;
                fs.store_box_bytes = compute_box_bytes(node, fbox);
                break;
            }
        }
    }
    const double root_b = static_cast<double>(std::max<int64_t>(1, node.estimated_root_bytes));
    if (spec.placement == PlacementKind::StoreAtComputeAt) {
        fs.evaluation_multiplier = kSlidingWindowEvalMultiplier;
    } else {
        fs.evaluation_multiplier = std::clamp(
            (static_cast<double>(site_trips) * static_cast<double>(fs.compute_box_bytes)) / root_b,
            1.0, kMaxNestedEvalMultiplier);
    }
}

// Reserves Func `func_idx`'s `GPUShared` store box in its root kernel's liveness arena, marking
// `diag` capacity-infeasible when it overflows and `active`.
void reserve_gpu_shared(const FuncGraphInfo &dag,
                        const ScheduleTree &tree,
                        int func_idx,
                        const EvaluatedFuncState &fs,
                        bool active,
                        ScheduleSimulation &diag) {
    const auto sites = collect_effective_read_sites(dag, tree, func_idx);
    const int death = compute_gpu_shared_death_step(dag, tree, fs.root_host_index, func_idx, sites);
    if (!diag.gpu_shared_arena.can_fit(fs.root_host_index, func_idx, death, fs.store_box_bytes) && active) {
        diag.capacities_feasible = false;
        note_reject(diag, "gpu_shared_overflow:" + dag.nodes[static_cast<size_t>(func_idx)].name);
    }
    diag.gpu_shared_arena.reserve(fs.root_host_index, func_idx, death, fs.store_box_bytes);
}

// Returns an inlined Func's evaluation multiplier: the sum over consumer call sites of the
// consumer's multiplier (>= 1). Transitive AST op charging runs in forward topological order
// after loop simulation so multi-hop inline chains accumulate every upstream producer's ops.
double compute_inline_eval_multiplier(const FuncGraphInfo &dag,
                                      const FuncNode &node,
                                      int func_idx,
                                      const ScheduleSimulation &diag) {
    const int n = static_cast<int>(diag.funcs.size());
    double inl_mult = 0.0;
    for (const std::string &cname : std::set<std::string>(node.consumers.begin(), node.consumers.end())) {
        const FuncNode *cn = dag.find_node(cname);
        if (cn == nullptr || cn->topo_index <= func_idx || cn->topo_index >= n) {
            continue;
        }
        const EvaluatedFuncState &cfs = diag.funcs[static_cast<size_t>(cn->topo_index)];
        for (const EdgeFootprint &ef : cn->incoming_edges) {
            if (ef.producer_name == node.name) {
                inl_mult += std::max(1, ef.call_site_count) * cfs.evaluation_multiplier;
            }
        }
    }
    return std::max(1.0, inl_mult);
}

// Analytical Roofline + allocation + launch + AST-compile cost of one evaluated Func.
// Accounts for every stage's pure domain and RDom extents (so reductions/GEMMs scale with K).
AnalyticalFuncCost estimate_func_cost(const FuncNode &node,
                                      const FuncScheduleSpec &spec,
                                      const EvaluatedFuncState &fs,
                                      const TraceReport *trace,
                                      const HardwareModel &hw_model,
                                      const TierBudgets &budgets) {
    const CostModelParams &costs = hw_model.costs;
    AnalyticalFuncCost fc;
    double total_stage_ops = 0.0;
    for (const StageAnalysis &sa : node.stages) {
        double st_pts = 1.0;
        if (sa.stage_index == 0 || sa.pure_dims.empty()) {
            st_pts = static_cast<double>(std::max<int64_t>(1, node.estimated_root_points));
        } else {
            for (const DimBound &d : sa.pure_dims) {
                st_pts *= static_cast<double>(std::max<int64_t>(1, d.extent_est));
            }
        }
        for (const DimBound &r : sa.rvars) {
            st_pts *= static_cast<double>(std::max<int64_t>(1, r.extent_est));
        }
        const double st_ops =
            static_cast<double>(std::max<int64_t>(1, sa.ops.total_alu_ops() + sa.ops.loads));
        total_stage_ops += st_pts * st_ops;
    }
    if (total_stage_ops <= 0.0) {
        const double base_pts = static_cast<double>(std::max<int64_t>(1, node.estimated_root_points));
        const double ops_per_pt = static_cast<double>(std::max<int64_t>(1, total_node_alu_ops(node)));
        total_stage_ops = base_pts * ops_per_pt;
    }
    fc.compute_ns = (total_stage_ops * fs.evaluation_multiplier) /
                    std::max(1.0, costs.sustained_alu_ops_per_ns);

    if (spec.placement == PlacementKind::ComputeInline && !node.is_output) {
        return fc;
    }

    const double root_bytes = static_cast<double>(std::max<int64_t>(1, node.estimated_root_bytes));
    if (spec.placement == PlacementKind::ComputeRoot || node.is_output) {
        const double eff_bw = (budgets.slc > 0 && root_bytes <= static_cast<double>(budgets.slc)) ?
                                  costs.slc_bw_bytes_per_ns :
                                  costs.dram_bw_bytes_per_ns;
        fc.mem_transfer_ns = ((node.is_output ? 1.0 : 2.0) * root_bytes) / std::max(1.0, eff_bw);
        if (!node.is_output) {
            fc.alloc_ns = root_bytes * costs.alloc_ns_per_byte;
        }
        const uint64_t par_tasks =
            estimate_parallel_task_trips(node, trace, spec, hw_model.caps.is_gpu);
        fc.launch_sync_ns = costs.launch_or_barrier_ns +
                            (hw_model.caps.is_gpu ? 0.0 :
                                                    static_cast<double>(par_tasks) * costs.per_task_dispatch_ns);
        if (fs.realized_ast_ops > kFreeAstOps) {
            fc.ast_compile_penalty_ns =
                static_cast<double>(fs.realized_ast_ops - kFreeAstOps) * costs.ast_inline_compile_penalty_ns_per_op;
        }
    } else {
        const uint64_t buf_b = fs.store_box_bytes;
        const double tier_bw = (buf_b <= budgets.l1 || buf_b <= budgets.gpu_shared) ? costs.l1_bw_bytes_per_ns :
                               (buf_b <= budgets.l2)                                ? costs.l2_bw_bytes_per_ns :
                                                                                      costs.dram_bw_bytes_per_ns;
        fc.mem_transfer_ns = (2.0 * root_bytes * fs.evaluation_multiplier) / std::max(1.0, tier_bw);
    }
    return fc;
}

}  // namespace

ScheduleSimulation simulate_schedule(const FuncGraphInfo &dag,
                                     const TraceReport *trace,
                                     const ScheduleTree &tree,
                                     const HardwareModel &hw_model,
                                     int subgraph_id) {
    ScheduleSimulation diag;
    const size_t n = std::min(dag.nodes.size(), tree.funcs.size());
    diag.funcs.resize(n);

    // Funcs whose legality, capacity, and cost are reported (the subgraph, or every Func).
    const bool scoped_subgraph =
        (subgraph_id >= 0 && subgraph_id < static_cast<int>(dag.subgraphs.size()));
    std::vector<bool> active(n, !scoped_subgraph);
    if (scoped_subgraph) {
        for (int idx : dag.subgraphs[static_cast<size_t>(subgraph_id)].func_indices) {
            if (idx >= 0 && static_cast<size_t>(idx) < n) {
                active[static_cast<size_t>(idx)] = true;
            }
        }
    }

    std::vector<bool> needed = active;
    if (scoped_subgraph) {
        // Expand upward along anchors and inlined consumers so enclosing scopes and inline
        // evaluation multipliers match whole-DAG simulation for every active Func.
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t i = 0; i < n; ++i) {
                if (!needed[i]) {
                    continue;
                }
                const FuncNode &fn = dag.nodes[i];
                const FuncScheduleSpec &sp = tree.funcs[i];
                auto mark_name = [&](const std::string &nm) {
                    if (!nm.empty()) {
                        if (const FuncNode *tn = dag.find_node(nm);
                            tn != nullptr && tn->topo_index >= 0 &&
                            static_cast<size_t>(tn->topo_index) < n &&
                            !needed[static_cast<size_t>(tn->topo_index)]) {
                            needed[static_cast<size_t>(tn->topo_index)] = true;
                            changed = true;
                        }
                    }
                };
                mark_name(sp.compute_at_func);
                mark_name(sp.store_at_func);
                for (const StagingSpec &vn : sp.stagings) {
                    mark_name(vn.effective_anchor_func());
                }
                if (sp.placement == PlacementKind::ComputeInline) {
                    for (const std::string &cn : fn.consumers) {
                        mark_name(cn);
                    }
                }
            }
        }
        // Expand downward across inlined producers (for transitive AST ops) and any sibling
        // nested inside an active root host (for GPU shared-memory liveness).
        for (int i = static_cast<int>(n) - 1; i >= 0; --i) {
            if (!needed[static_cast<size_t>(i)] && hw_model.caps.is_gpu) {
                const int rh = resolve_root_owner(dag, tree, i);
                if (rh >= 0 && static_cast<size_t>(rh) < n && needed[static_cast<size_t>(rh)]) {
                    needed[static_cast<size_t>(i)] = true;
                }
            }
            if (!needed[static_cast<size_t>(i)]) {
                continue;
            }
            for (const std::string &pn : dag.nodes[static_cast<size_t>(i)].producers) {
                if (const FuncNode *pnode = dag.find_node(pn);
                    pnode != nullptr && pnode->topo_index >= 0 &&
                    static_cast<size_t>(pnode->topo_index) < n &&
                    tree.funcs[static_cast<size_t>(pnode->topo_index)].placement ==
                        PlacementKind::ComputeInline) {
                    needed[static_cast<size_t>(pnode->topo_index)] = true;
                }
            }
        }
    }

    TierBudgets budgets;
    budgets.gpu_shared = hw_model.memory.effective_budget(MemoryTierId::GPUShared, kDefaultGpuSharedBudget);
    budgets.l1 = hw_model.memory.effective_budget(MemoryTierId::L1D, kDefaultL1Budget);
    budgets.l2 = hw_model.memory.effective_budget(MemoryTierId::L2, kDefaultL2Budget);
    budgets.slc = hw_model.memory.effective_budget(MemoryTierId::SLCOrLLC, 0ULL);
    diag.gpu_shared_arena.reset(n, budgets.gpu_shared);

    // 1. Simulate stage loop nests and resolve root hosts in reverse topological order.
    for (int i = static_cast<int>(n) - 1; i >= 0; --i) {
        if (!needed[static_cast<size_t>(i)]) {
            continue;
        }
        const FuncNode &node = dag.nodes[static_cast<size_t>(i)];
        const FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(i)];
        const bool is_active = active[static_cast<size_t>(i)];
        EvaluatedFuncState &fs = diag.funcs[static_cast<size_t>(i)];
        fs.func_index = i;
        fs.root_host_index = resolve_root_owner(dag, tree, i);
        fs.realized_ast_ops = total_node_alu_ops(node);

        const int n_st = num_func_stages(node);
        fs.stages.resize(static_cast<size_t>(std::max(1, n_st)));
        fs.scope_paths.resize(static_cast<size_t>(std::max(1, n_st)));

        std::vector<ScopeEntry> enclosing_prefix;
        if (!resolve_enclosing_prefix(dag, diag, spec, i, &enclosing_prefix) && is_active) {
            diag.legal = false;
            note_reject(diag, "missing_compute_at_var:" + node.name);
        }

        for (int s = 0; s < n_st; ++s) {
            SimulatedStage sim = simulate_func_stage(node, trace, spec, s);
            if (!sim.valid && spec.placement != PlacementKind::ComputeInline && is_active) {
                diag.legal = false;
                note_reject(diag, "invalid_stage_loops:" + node.name);
            }
            fs.scope_paths[static_cast<size_t>(s)] = stage_scope_path(node, sim, enclosing_prefix);
            fs.stages[static_cast<size_t>(s)] = std::move(sim);
        }

        // Compute exact box extents & evaluation multiplier.
        fs.compute_box.resize(node.root_bounds.size());
        for (size_t d = 0; d < node.root_bounds.size(); ++d) {
            fs.compute_box[d] = std::max<int64_t>(1, node.root_bounds[d].extent_est);
        }

        if (spec.placement == PlacementKind::ComputeRoot || node.is_output) {
            fs.compute_box_bytes = static_cast<uint64_t>(std::max<int64_t>(1, node.estimated_root_bytes));
            fs.store_box_bytes = fs.compute_box_bytes;
            fs.evaluation_multiplier = 1.0;
        } else if ((spec.placement == PlacementKind::ComputeAt ||
                    spec.placement == PlacementKind::StoreAtComputeAt) &&
                   !spec.compute_at_func.empty()) {
            const FuncNode *anchor = dag.find_node(spec.compute_at_func);
            if (anchor != nullptr && anchor->topo_index >= 0 && anchor->topo_index < static_cast<int>(n)) {
                nested_box_and_multiplier(dag, trace, tree, diag, node, spec, *anchor, fs);
                if (hw_model.caps.is_gpu &&
                    (spec.memory_type == MemoryType::GPUShared ||
                     spec.memory_type == MemoryType::GPUSharedAsync) &&
                    fs.root_host_index >= 0) {
                    reserve_gpu_shared(dag, tree, i, fs, is_active, diag);
                }
            }
        } else if (spec.placement == PlacementKind::ComputeInline) {
            fs.evaluation_multiplier = compute_inline_eval_multiplier(dag, node, i, diag);
        }

        // Account for `WrapEdge` GPUShared / GPUSharedAsync staging allocations in the shared arena.
        if (hw_model.caps.is_gpu) {
            for (const StagingSpec &vn : spec.stagings) {
                if (vn.kind == StagingKind::WrapEdge && vn.est_bytes > 0 &&
                    (vn.memory_type == MemoryType::GPUShared ||
                     vn.memory_type == MemoryType::GPUSharedAsync)) {
                    const FuncNode *an = dag.find_node(vn.effective_anchor_func());
                    const int host_idx = an != nullptr ? resolve_root_owner(dag, tree, an->topo_index) :
                                                         fs.root_host_index;
                    if (host_idx >= 0) {
                        const int birth = an != nullptr ? an->topo_index : i;
                        const int death = compute_gpu_shared_death_step(
                            dag, tree, host_idx, birth, {{birth, 0}});
                        if (!diag.gpu_shared_arena.can_fit(host_idx, birth, death, vn.est_bytes) && is_active) {
                            diag.capacities_feasible = false;
                            note_reject(diag, "gpu_shared_wrap_overflow:" + node.name);
                        }
                        diag.gpu_shared_arena.reserve(host_idx, birth, death, vn.est_bytes);
                    }
                }
            }
        }
    }

    // 1b. Propagate inlined AST ops in forward topological order so multi-hop inline chains
    //     charge their full transitive op count onto every realized consumer.
    for (size_t i = 0; i < n; ++i) {
        if (!needed[i]) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        const FuncScheduleSpec &spec = tree.funcs[i];
        if (spec.placement != PlacementKind::ComputeInline || node.is_output) {
            continue;
        }
        const int64_t ops_i = diag.funcs[i].realized_ast_ops;
        for (const std::string &cname : std::set<std::string>(node.consumers.begin(), node.consumers.end())) {
            const FuncNode *cn = dag.find_node(cname);
            if (cn != nullptr && cn->topo_index > static_cast<int>(i) &&
                static_cast<size_t>(cn->topo_index) < n) {
                diag.funcs[static_cast<size_t>(cn->topo_index)].realized_ast_ops += ops_i;
            }
        }
    }

    // 2. Unified analytical Roofline + allocation + launch + AST compile complexity breakdown.
    for (size_t idx = 0; idx < n; ++idx) {
        if (!active[idx]) {
            continue;
        }
        const FuncNode &node = dag.nodes[idx];
        const FuncScheduleSpec &spec = tree.funcs[idx];
        if (node.is_extern || (node.is_wrapper && node.producers.empty() && spec.stagings.empty())) {
            continue;
        }
        EvaluatedFuncState &fs = diag.funcs[idx];
        fs.cost = estimate_func_cost(node, spec, fs, trace, hw_model, budgets);
        diag.total_runtime_ns += fs.cost.runtime_ns();
        diag.total_objective_ns += fs.cost.objective_ns();
    }

    return diag;
}

double simulated_objective_ns(const FuncGraphInfo &dag,
                              const TraceReport *trace,
                              const ScheduleTree &tree,
                              const HardwareModel &hw_model,
                              int subgraph_id) {
    const ScheduleSimulation diag = simulate_schedule(dag, trace, tree, hw_model, subgraph_id);
    if (!diag.legal || !diag.capacities_feasible) {
        return std::numeric_limits<double>::infinity();
    }
    return diag.total_objective_ns;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
