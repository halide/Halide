#include "ScheduleState.h"

#include "SaturatingMath.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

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
    const StageDimsInfo dims = extract_stage_dims(node, trace, st.stage_index);
    for (const DimBound &d : dims.pure_dims) {
        comps[d.var] = {{d.var, 1}};
    }
    for (const DimBound &d : dims.rvars) {
        comps[d.var] = {{d.var, 1}};
    }
    for (const SplitDirective &sp : st.splits) {
        auto it = comps.find(sp.old_var);
        if (it == comps.end() || it->second.size() != 1) {
            return std::nullopt;
        }
        const auto [root, step] = it->second[0];
        comps[sp.inner_var] = {{root, step}};
        comps[sp.outer_var] = {{root, step * std::max<int64_t>(1, sp.factor)}};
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
    if (stage_idx < node.stages.size()) {
        const StageAnalysis &sa = node.stages[stage_idx];
        for (const auto &d : sa.pure_dims) {
            meta.est_extent[d.var] = static_cast<uint64_t>((std::max)(int64_t{1}, d.extent_est));
            meta.known_extent[d.var] = (stage_idx == 0 && root_extents_known) ? d.extent_est : 0;
            meta.origin_dim[d.var] = d.var;
        }
        for (const auto &r : sa.rvars) {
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
                it->second = static_cast<uint64_t>(be.extent);
            }
        }
    }
    if (stage_idx >= spec.stages.size()) {
        return meta;
    }

    const StageScheduleSpec &ss = spec.stages[stage_idx];
    for (const SplitDirective &sp : ss.splits) {
        const uint64_t factor = static_cast<uint64_t>((std::max)(1, sp.factor));
        const auto eit = meta.est_extent.find(sp.old_var);
        const uint64_t parent_est = (eit != meta.est_extent.end()) ? eit->second : factor;
        meta.est_extent[sp.inner_var] = factor;
        meta.est_extent[sp.outer_var] = (std::max)(uint64_t{1}, (parent_est + factor - 1ULL) / factor);

        const int64_t ke = meta.known_extent.count(sp.old_var) ? meta.known_extent[sp.old_var] : 0;
        const int64_t kf = static_cast<int64_t>(factor);
        meta.known_extent[sp.outer_var] = ke > 0 ? (ke + kf - 1) / kf : 0;
        meta.known_extent[sp.inner_var] = kf;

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

ScheduleDiagnosis analyze_schedule_state(const FuncGraphInfo &dag,
                                         const TraceReport *trace,
                                         const ScheduleTree &tree,
                                         const HardwareModel &hw_model,
                                         int subgraph_id) {
    ScheduleDiagnosis diag;
    const size_t n = std::min(dag.nodes.size(), tree.funcs.size());
    diag.funcs.resize(n);

    std::unordered_set<int> active_set;
    if (subgraph_id >= 0 && subgraph_id < static_cast<int>(dag.subgraphs.size())) {
        for (int idx : dag.subgraphs[static_cast<size_t>(subgraph_id)].func_indices) {
            active_set.insert(idx);
        }
    } else {
        for (size_t i = 0; i < n; ++i) {
            active_set.insert(static_cast<int>(i));
        }
    }

    const uint64_t sh_budget = hw_model.memory.effective_budget(MemoryTierId::GPUShared, 24576ULL);
    const uint64_t l1_budget = hw_model.memory.effective_budget(MemoryTierId::L1D, 24576ULL);
    const uint64_t l2_budget = hw_model.memory.effective_budget(MemoryTierId::L2, 524288ULL);
    const uint64_t slc_budget = hw_model.memory.effective_budget(MemoryTierId::SLCOrLLC, 0ULL);
    diag.gpu_shared_arena.reset(n, sh_budget);

    // 1. Simulate stage loop nests and resolve root hosts in reverse topological order.
    for (int i = static_cast<int>(n) - 1; i >= 0; --i) {
        const FuncNode &node = dag.nodes[static_cast<size_t>(i)];
        const FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(i)];
        EvaluatedFuncState &fs = diag.funcs[static_cast<size_t>(i)];
        fs.func_index = i;
        fs.root_host_index = resolve_root_owner(dag, tree, i);
        fs.realized_ast_ops = total_node_alu_ops(node);

        const int n_st = num_func_stages(node);
        fs.stages.resize(static_cast<size_t>(std::max(1, n_st)));
        fs.scope_paths.resize(static_cast<size_t>(std::max(1, n_st)));

        std::vector<ScopeEntry> enclosing_prefix;
        if ((spec.placement == PlacementKind::ComputeAt ||
             spec.placement == PlacementKind::StoreAtComputeAt) &&
            !spec.compute_at_func.empty()) {
            if (const FuncNode *anchor = dag.find_node(spec.compute_at_func)) {
                if (anchor->topo_index > i && anchor->topo_index < static_cast<int>(n)) {
                    const auto &anc_paths = diag.funcs[static_cast<size_t>(anchor->topo_index)].scope_paths;
                    for (const auto &p : anc_paths) {
                        auto vit = std::find_if(p.begin(), p.end(), [&](const ScopeEntry &se) {
                            return se.func_name == anchor->name && se.var_name == spec.compute_at_var;
                        });
                        if (vit != p.end()) {
                            enclosing_prefix.assign(p.begin(), vit + 1);
                            break;
                        }
                    }
                    if (enclosing_prefix.empty() && active_set.count(i) > 0) {
                        diag.legal = false;
                        if (diag.reject_reason.empty()) {
                            diag.reject_reason = "missing_compute_at_var:" + node.name;
                        }
                    }
                }
            }
        }

        for (int s = 0; s < n_st; ++s) {
            SimulatedStage sim = simulate_func_stage(node, trace, spec, s);
            if (!sim.valid && spec.placement != PlacementKind::ComputeInline && active_set.count(i) > 0) {
                diag.legal = false;
                if (diag.reject_reason.empty()) {
                    diag.reject_reason = "invalid_stage_loops:" + node.name;
                }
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
                std::vector<int64_t> req_box = required_producer_box_at(
                    dag, trace, node, *anchor, tree.funcs[static_cast<size_t>(anchor->topo_index)],
                    spec.compute_at_var);
                uint64_t site_trips = 1;
                for (const auto &p : diag.funcs[static_cast<size_t>(anchor->topo_index)].scope_paths) {
                    for (const ScopeEntry &se : p) {
                        site_trips = saturating_mul_u64_half_max(site_trips, static_cast<uint64_t>(std::max<int64_t>(1, se.trip_count_est)));
                        if (se.func_name == anchor->name && se.var_name == spec.compute_at_var) {
                            break;
                        }
                    }
                    break;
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
                    fs.evaluation_multiplier = 1.05;
                } else {
                    fs.evaluation_multiplier = std::clamp(
                        (static_cast<double>(site_trips) * static_cast<double>(fs.compute_box_bytes)) / root_b,
                        1.0, 16.0);
                }

                if (hw_model.caps.is_gpu &&
                    (spec.memory_type == MemoryType::GPUShared ||
                     spec.memory_type == MemoryType::GPUSharedAsync) &&
                    fs.root_host_index >= 0) {
                    const auto sites = collect_effective_read_sites(dag, tree, i);
                    const int death = compute_gpu_shared_death_step(dag, tree, fs.root_host_index, i, sites);
                    if (!diag.gpu_shared_arena.can_fit(fs.root_host_index, i, death, fs.store_box_bytes) &&
                        active_set.count(i) > 0) {
                        diag.capacities_feasible = false;
                        if (diag.reject_reason.empty()) {
                            diag.reject_reason = "gpu_shared_overflow:" + node.name;
                        }
                    }
                    diag.gpu_shared_arena.reserve(fs.root_host_index, i, death, fs.store_box_bytes);
                }
            }
        } else if (spec.placement == PlacementKind::ComputeInline) {
            double inl_mult = 0.0;
            for (const std::string &cname : std::set<std::string>(node.consumers.begin(), node.consumers.end())) {
                const FuncNode *cn = dag.find_node(cname);
                if (cn == nullptr || cn->topo_index <= i || cn->topo_index >= static_cast<int>(n)) {
                    continue;
                }
                const EvaluatedFuncState &cfs = diag.funcs[static_cast<size_t>(cn->topo_index)];
                for (const EdgeFootprint &ef : cn->incoming_edges) {
                    if (ef.producer_name == node.name) {
                        inl_mult += std::max(1, ef.call_site_count) * cfs.evaluation_multiplier;
                    }
                }
                diag.funcs[static_cast<size_t>(cn->topo_index)].realized_ast_ops += fs.realized_ast_ops;
            }
            fs.evaluation_multiplier = std::max(1.0, inl_mult);
        }
    }

    // 2. Unified analytical Roofline + allocation + launch + AST compile complexity breakdown.
    const CostModelParams &costs = hw_model.costs;
    for (int idx : active_set) {
        if (idx < 0 || static_cast<size_t>(idx) >= n) {
            continue;
        }
        const FuncNode &node = dag.nodes[static_cast<size_t>(idx)];
        const FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(idx)];
        if (node.is_extern || (node.is_wrapper && node.producers.empty() && spec.virtual_nodes.empty())) {
            continue;
        }
        EvaluatedFuncState &fs = diag.funcs[static_cast<size_t>(idx)];
        AnalyticalFuncCost &fc = fs.cost;

        const double base_pts = static_cast<double>(std::max<int64_t>(1, node.estimated_root_points));
        const double ops_per_pt = static_cast<double>(std::max<int64_t>(1, total_node_alu_ops(node)));
        fc.compute_ns = (base_pts * fs.evaluation_multiplier * ops_per_pt) /
                        std::max(1.0, costs.sustained_alu_ops_per_ns);

        if (spec.placement == PlacementKind::ComputeInline && !node.is_output) {
            diag.total_runtime_ns += fc.runtime_ns();
            diag.total_objective_ns += fc.objective_ns();
            continue;
        }

        const double root_bytes = static_cast<double>(std::max<int64_t>(1, node.estimated_root_bytes));
        if (spec.placement == PlacementKind::ComputeRoot || node.is_output) {
            const double eff_bw = (slc_budget > 0 && root_bytes <= static_cast<double>(slc_budget)) ?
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
            if (fs.realized_ast_ops > 64) {
                fc.ast_compile_penalty_ns =
                    static_cast<double>(fs.realized_ast_ops - 64) * costs.ast_inline_compile_penalty_ns_per_op;
            }
        } else {
            const uint64_t buf_b = fs.store_box_bytes;
            const double tier_bw = (buf_b <= l1_budget || buf_b <= sh_budget) ? costs.l1_bw_bytes_per_ns :
                                   (buf_b <= l2_budget)                       ? costs.l2_bw_bytes_per_ns :
                                                                                costs.dram_bw_bytes_per_ns;
            fc.mem_transfer_ns = (2.0 * root_bytes * fs.evaluation_multiplier) / std::max(1.0, tier_bw);
        }

        diag.total_runtime_ns += fc.runtime_ns();
        diag.total_objective_ns += fc.objective_ns();
    }

    return diag;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
