#include "synthesis/Rewrites.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "schedule/Simulation.h"

#include <algorithm>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// GPU block shape of the cooperative copy loop of a `clone_in` (`SplitCone`) staging node.
constexpr int kSplitConeGpuBlockX = 16;
constexpr int kSplitConeGpuBlockY = 8;

// The spec of `func_idx`, or nullptr if `tree` has no such Func or any bit in `lock` is set on it.
FuncScheduleSpec *unlocked_spec(ScheduleTree &tree, int func_idx, uint32_t lock) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= tree.funcs.size()) {
        return nullptr;
    }
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    return (lock != ScheduleLock::None && (spec.lock_mask & lock) != 0u) ? nullptr : &spec;
}

// As above, but also requires `func_idx` to name a node of `dag`.
FuncScheduleSpec *unlocked_spec(ScheduleTree &tree, const FuncGraphInfo &dag, int func_idx, uint32_t lock) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= dag.nodes.size()) {
        return nullptr;
    }
    return unlocked_spec(tree, func_idx, lock);
}

// Whether `node` may move to a new compute site: it is not an output or extern, and no other
// Func is placed inside its loops.
bool relocatable(const ScheduleTree &tree, const FuncNode &node) {
    return !node.is_output && !is_extern_func(node) && nothing_anchored_to(tree, node.name);
}

}  // namespace

bool place_inline(ScheduleTree &tree, const FuncGraphInfo &dag, int func_idx) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Placement);
    if (spec == nullptr) {
        return false;
    }
    const FuncNode &node = dag.nodes[static_cast<size_t>(func_idx)];
    if (!can_inline_func(node) || !relocatable(tree, node)) {
        return false;
    }
    spec->placement = PlacementKind::ComputeInline;
    spec->clear_anchors();
    spec->hoist_storage = false;
    spec->fold_storage.reset();
    spec->stages.clear();
    return true;
}

bool place_root(ScheduleTree &tree,
                const FuncGraphInfo &dag,
                const TraceReport *trace,
                const Target &target,
                const HardwareProfile &hw,
                const GrammarConfig &gtune,
                int func_idx) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Placement);
    if (spec == nullptr) {
        return false;
    }
    const uint32_t saved_lock = spec->lock_mask;
    *spec = build_safe_root_func_spec(dag.nodes[static_cast<size_t>(func_idx)], trace, target, hw, gtune);
    spec->lock_mask = saved_lock;
    return true;
}

bool place_compute_at(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      int func_idx,
                      const std::string &host_func,
                      const std::string &at_var,
                      MemoryType mem_type,
                      bool hoist_storage) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Placement);
    if (spec == nullptr || host_func.empty() || at_var.empty() ||
        !relocatable(tree, dag.nodes[static_cast<size_t>(func_idx)])) {
        return false;
    }
    const bool moved = (spec->placement != PlacementKind::ComputeAt ||
                        spec->compute_at_func != host_func || spec->compute_at_var != at_var);
    spec->placement = PlacementKind::ComputeAt;
    spec->compute_at_func = host_func;
    spec->compute_at_var = at_var;
    spec->store_at_func.clear();
    spec->store_at_var.clear();
    spec->fold_storage.reset();
    if (moved) {
        spec->bound_extents.clear();
    }
    spec->hoist_storage = hoist_storage;
    if (!spec->has_lock(ScheduleLock::Storage)) {
        spec->memory_type = mem_type;
    }
    return true;
}

bool place_sliding_window(ScheduleTree &tree,
                          const FuncGraphInfo &dag,
                          int func_idx,
                          const std::string &host_func,
                          const std::string &store_var,
                          const std::string &compute_var,
                          const std::string &fold_dim,
                          int fold_factor) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Placement);
    if (spec == nullptr || host_func.empty() || store_var.empty() || compute_var.empty() ||
        store_var == compute_var || !relocatable(tree, dag.nodes[static_cast<size_t>(func_idx)])) {
        return false;
    }
    spec->placement = PlacementKind::StoreAtComputeAt;
    spec->store_at_func = host_func;
    spec->store_at_var = store_var;
    spec->compute_at_func = host_func;
    spec->compute_at_var = compute_var;
    spec->bound_extents.clear();
    spec->hoist_storage = true;
    if (!spec->has_lock(ScheduleLock::Storage)) {
        spec->memory_type = MemoryType::Auto;
        if (!fold_dim.empty() && fold_factor >= 2) {
            spec->fold_storage = StorageFoldSpec{fold_dim, fold_factor, true};
        }
    }
    return true;
}

bool add_clone_in(ScheduleTree &tree,
                  const FuncGraphInfo &dag,
                  int func_idx,
                  const std::vector<std::string> &consumers,
                  const std::string &anchor_func,
                  const std::string &compute_var,
                  const std::string &store_var,
                  MemoryType mem_type,
                  int vec_lanes,
                  bool hoist_storage,
                  uint64_t est_bytes) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Placement);
    if (spec == nullptr || consumers.empty() || anchor_func.empty() || compute_var.empty()) {
        return false;
    }
    const FuncNode &node = dag.nodes[static_cast<size_t>(func_idx)];
    if (node.is_output || is_extern_func(node) || consumers.size() >= node.consumers.size()) {
        return false;
    }
    StagingSpec vn;
    vn.kind = StagingKind::SplitCone;
    vn.consumer_funcs = consumers;
    vn.anchor_func = anchor_func;
    vn.compute_at_var = compute_var;
    vn.store_at_var = store_var;
    vn.memory_type = mem_type;
    vn.vec_lanes = std::max(1, vec_lanes);
    vn.hoist_storage = hoist_storage;
    vn.est_bytes = est_bytes;
    vn.bx = kSplitConeGpuBlockX;
    vn.by = kSplitConeGpuBlockY;
    spec->stagings.push_back(std::move(vn));
    return true;
}

bool add_wrapper_in(ScheduleTree &tree,
                    const FuncGraphInfo &dag,
                    int func_idx,
                    StagingSpec wrap_spec) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Placement);
    if (spec == nullptr || is_extern_func(dag.nodes[static_cast<size_t>(func_idx)])) {
        return false;
    }
    wrap_spec.kind = StagingKind::WrapEdge;
    spec->stagings.push_back(std::move(wrap_spec));
    return true;
}

bool add_self_wrapper(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      int func_idx,
                      const std::string &outer_var,
                      MemoryType mem_type,
                      int vec_lanes) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Placement);
    if (spec == nullptr || outer_var.empty() || spec->placement != PlacementKind::ComputeRoot) {
        return false;
    }
    const FuncNode &node = dag.nodes[static_cast<size_t>(func_idx)];
    if (node.is_output || is_extern_func(node)) {
        return false;
    }
    StagingSpec vn;
    vn.kind = StagingKind::SelfWrapRoot;
    vn.consumer_funcs = node.consumers;
    vn.compute_at_var = outer_var;
    vn.memory_type = mem_type;
    vn.vec_lanes = std::max(1, vec_lanes);
    spec->stagings.push_back(std::move(vn));
    return true;
}

bool set_rfactor(ScheduleTree &tree,
                 const FuncGraphInfo &dag,
                 int func_idx,
                 int stage_idx,
                 const std::string &rvar_name,
                 int factor,
                 bool vectorize_intermediate) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Stages);
    if (spec == nullptr || stage_idx < 1 || rvar_name.empty() || factor < 2 ||
        !check_update_associativity(dag.nodes[static_cast<size_t>(func_idx)], stage_idx).associative) {
        return false;
    }
    StageScheduleSpec *st = find_stage_spec(*spec, stage_idx);
    if (st == nullptr) {
        StageScheduleSpec added;
        added.stage_index = stage_idx;
        spec->stages.push_back(std::move(added));
        st = &spec->stages.back();
    }
    st->splits.erase(std::remove_if(st->splits.begin(), st->splits.end(),
                                    [](const SplitDirective &sp) { return sp.is_rvar; }),
                     st->splits.end());
    st->reorder_vars.clear();
    st->bindings.erase(std::remove_if(st->bindings.begin(), st->bindings.end(),
                                      [](const LoopBinding &lb) { return lb.is_rvar; }),
                       st->bindings.end());
    st->rfactor = RFactorSpec{true, rvar_name, "pg_rf_o", "pg_rf_i", "pg_rf_u", factor, vectorize_intermediate};
    return true;
}

bool set_stage_loops(ScheduleTree &tree,
                     const FuncGraphInfo &dag,
                     int func_idx,
                     StageScheduleSpec stage_plan) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Stages);
    if (spec == nullptr) {
        return false;
    }
    if (StageScheduleSpec *st = find_stage_spec(*spec, stage_plan.stage_index)) {
        *st = std::move(stage_plan);
    } else {
        spec->stages.push_back(std::move(stage_plan));
    }
    return true;
}

bool set_loop_bindings(ScheduleTree &tree,
                       int func_idx,
                       int stage_idx,
                       const std::vector<LoopBinding> &bindings,
                       const std::vector<TargetDirective> &stage_directives,
                       const std::vector<TargetDirective> &func_directives,
                       MemoryType mem_override) {
    FuncScheduleSpec *spec = unlocked_spec(tree, func_idx, ScheduleLock::None);
    if (spec == nullptr) {
        return false;
    }
    const bool touches_stages = !bindings.empty() || !stage_directives.empty();
    const bool touches_storage = mem_override != MemoryType::Auto || !func_directives.empty();
    if ((touches_stages && spec->has_lock(ScheduleLock::Stages)) ||
        (touches_storage && spec->has_lock(ScheduleLock::Storage))) {
        return false;
    }
    if (mem_override != MemoryType::Auto) {
        spec->memory_type = mem_override;
    }
    for (const TargetDirective &fd : func_directives) {
        add_target_directive(spec->target_directives, fd);
    }
    if (!touches_stages) {
        return touches_storage;
    }
    StageScheduleSpec *st = find_stage_spec(*spec, stage_idx);
    if (st == nullptr) {
        return false;
    }
    if (!bindings.empty()) {
        st->bindings = bindings;
    }
    for (const TargetDirective &sd : stage_directives) {
        add_target_directive(st->target_directives, sd);
    }
    return true;
}

bool set_storage_layout(ScheduleTree &tree,
                        int func_idx,
                        const std::vector<std::string> &storage_order,
                        const std::string &align_dim,
                        int align_modulus,
                        bool reset_storage_order,
                        bool clear_alignment) {
    FuncScheduleSpec *spec = unlocked_spec(tree, func_idx, ScheduleLock::Storage);
    if (spec == nullptr) {
        return false;
    }
    if (reset_storage_order) {
        spec->storage_order.clear();
    } else if (!storage_order.empty()) {
        spec->storage_order = storage_order;
    }
    if (clear_alignment) {
        spec->align_dim_var.clear();
        spec->align_modulus = 0;
    } else if (!align_dim.empty()) {
        spec->align_dim_var = align_dim;
        if (align_modulus >= 2) {
            spec->align_modulus = align_modulus;
        }
    }
    return true;
}

bool bind_storage(ScheduleTree &tree,
                  int func_idx,
                  const std::vector<std::string> &storage_order,
                  const std::string &align_dim,
                  int align_modulus,
                  bool reset_storage_order,
                  bool clear_alignment,
                  MemoryType mem_type,
                  bool set_mem_type,
                  const std::vector<BoundExtentSpec> &bound_extents,
                  bool replace_bounds) {
    if (!set_storage_layout(tree, func_idx, storage_order, align_dim, align_modulus,
                            reset_storage_order, clear_alignment)) {
        return false;
    }
    FuncScheduleSpec *spec = unlocked_spec(tree, func_idx, ScheduleLock::Storage);
    if (spec == nullptr) {
        return false;
    }
    if (set_mem_type) {
        spec->memory_type = mem_type;
    }
    if (replace_bounds) {
        spec->bound_extents = bound_extents;
    } else if (!bound_extents.empty()) {
        spec->bound_extents.insert(spec->bound_extents.end(), bound_extents.begin(), bound_extents.end());
    }
    return true;
}

bool fuse_siblings(ScheduleTree &tree,
                   const FuncGraphInfo &dag,
                   int func_idx,
                   const std::string &peer_func,
                   const std::string &var_name,
                   LoopAlignStrategy align) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Placement);
    const FuncId peer_id = dag.find_node_index(peer_func);
    const FuncScheduleSpec *peer =
        (peer_id != kInvalidFuncId) ? tree.spec_at(peer_id) : tree.find_func(peer_func);
    if (spec == nullptr || peer == nullptr || peer_func.empty() || var_name.empty() ||
        spec->func_name == peer_func) {
        return false;
    }
    spec->compute_with_func = peer_func;
    spec->compute_with_var = var_name;
    spec->compute_with_align = align;
    return true;
}

bool apply_staging_spec(ScheduleTree &tree,
                        const FuncGraphInfo &dag,
                        int func_idx,
                        StagingSpec spec,
                        bool replace_matching) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= dag.nodes.size() ||
        is_extern_func(dag.nodes[static_cast<size_t>(func_idx)])) {
        return false;
    }
    switch (spec.kind) {
    case StagingKind::WrapEdge: {
        if (!replace_matching) {
            return add_wrapper_in(tree, dag, func_idx, std::move(spec));
        }
        FuncScheduleSpec *fspec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Storage);
        if (fspec == nullptr) {
            return false;
        }
        const std::string eff_anc = spec.effective_anchor_func();
        for (StagingSpec &cur : fspec->stagings) {
            if (cur.kind == StagingKind::WrapEdge &&
                cur.consumer_funcs == spec.consumer_funcs &&
                (eff_anc.empty() || cur.effective_anchor_func() == eff_anc)) {
                cur = std::move(spec);
                return true;
            }
        }
        fspec->stagings.erase(
            std::remove_if(fspec->stagings.begin(), fspec->stagings.end(),
                           [](const StagingSpec &s) { return s.kind == StagingKind::WrapEdge; }),
            fspec->stagings.end());
        fspec->stagings.push_back(std::move(spec));
        return true;
    }
    case StagingKind::SelfWrapRoot: {
        if (spec.memory_type == MemoryType::Tile || !spec.anchor_func.empty()) {
            FuncScheduleSpec *fspec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Placement);
            if (fspec == nullptr || fspec->placement != PlacementKind::ComputeRoot ||
                spec.compute_at_var.empty()) {
                return false;
            }
            if (replace_matching) {
                fspec->stagings.clear();
            }
            fspec->stagings.push_back(std::move(spec));
            return true;
        }
        return add_self_wrapper(tree, dag, func_idx, spec.compute_at_var, spec.memory_type, spec.vec_lanes);
    }
    case StagingKind::SplitCone: {
        const int req_bx = spec.bx;
        const int req_by = spec.by;
        if (!add_clone_in(tree, dag, func_idx, spec.consumer_funcs, spec.effective_anchor_func(),
                          spec.compute_at_var, spec.store_at_var, spec.memory_type, spec.vec_lanes,
                          spec.hoist_storage, spec.est_bytes)) {
            return false;
        }
        if (req_bx > 0 && req_by > 0) {
            StagingSpec &added = tree.funcs[static_cast<size_t>(func_idx)].stagings.back();
            added.bx = req_bx;
            added.by = req_by;
        }
        return true;
    }
    case StagingKind::FactorReduction: {
        FuncScheduleSpec *fspec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Stages);
        if (fspec == nullptr) {
            return false;
        }
        fspec->stagings.push_back(std::move(spec));
        return true;
    }
    }
    return false;
}

bool specialize_func(ScheduleTree &tree,
                     int func_idx,
                     const std::vector<DimSpecializationSpec> &dim_specs,
                     const std::vector<ParamGuardSpec> &param_guards,
                     const std::vector<StageSpecialization> &stage_specs,
                     bool replace) {
    FuncScheduleSpec *spec = unlocked_spec(tree, func_idx, ScheduleLock::Stages);
    if (spec == nullptr) {
        return false;
    }
    if (replace) {
        if (dim_specs.empty() && param_guards.empty() && stage_specs.empty()) {
            spec->specializations.clear();
            spec->param_guards.clear();
            spec->stage_specializations.clear();
            return true;
        }
        if (!dim_specs.empty()) {
            spec->specializations = dim_specs;
        }
        if (!param_guards.empty()) {
            spec->param_guards = param_guards;
        }
        if (!stage_specs.empty()) {
            spec->stage_specializations = stage_specs;
        }
    } else {
        spec->specializations.insert(spec->specializations.end(), dim_specs.begin(), dim_specs.end());
        spec->param_guards.insert(spec->param_guards.end(), param_guards.begin(), param_guards.end());
        spec->stage_specializations.insert(spec->stage_specializations.end(),
                                           stage_specs.begin(), stage_specs.end());
    }
    return true;
}

bool replace_func_spec(ScheduleTree &tree,
                       const FuncGraphInfo &dag,
                       int func_idx,
                       FuncScheduleSpec new_spec,
                       uint32_t required_unlocked_mask) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, required_unlocked_mask);
    if (spec == nullptr) {
        return false;
    }
    const uint32_t saved_lock = spec->lock_mask;
    new_spec.func_index = func_idx;
    new_spec.func_name = dag.nodes[static_cast<size_t>(func_idx)].name;
    new_spec.lock_mask |= saved_lock;
    *spec = std::move(new_spec);
    return true;
}

bool set_split_factor(ScheduleTree &tree,
                      int func_idx,
                      int stage_idx,
                      size_t split_idx,
                      int new_factor,
                      int FuncScheduleSpec::*tile_field,
                      const std::string &fold_dim) {
    FuncScheduleSpec *spec = unlocked_spec(tree, func_idx, ScheduleLock::Stages);
    if (spec == nullptr || new_factor < 1 || spec->has_lock(ScheduleLock::SplitFactors)) {
        return false;
    }
    StageScheduleSpec *st = find_stage_spec(*spec, stage_idx);
    if (st == nullptr || split_idx >= st->splits.size()) {
        return false;
    }
    const int old_factor = st->splits[split_idx].factor;
    st->splits[split_idx].factor = new_factor;
    if (tile_field != nullptr) {
        spec->*tile_field = new_factor;
    }
    if (!spec->has_lock(ScheduleLock::Storage)) {
        if (new_factor > old_factor && spec->memory_type == MemoryType::Stack) {
            spec->memory_type = MemoryType::Auto;
        }
        if (!fold_dim.empty() && spec->fold_storage.has_value() &&
            spec->fold_storage->dim_var == fold_dim && spec->fold_storage->factor > 0) {
            spec->fold_storage->factor = (std::max)(spec->fold_storage->factor, new_factor * 2);
        }
    }
    return true;
}

bool set_never_partition(ScheduleTree &tree, int func_idx, bool value) {
    FuncScheduleSpec *spec = unlocked_spec(tree, func_idx, ScheduleLock::Stages);
    if (spec == nullptr) {
        return false;
    }
    spec->never_partition_all = value;
    return true;
}

bool add_prefetch(ScheduleTree &tree, int func_idx, int stage_idx, PrefetchSpec prefetch) {
    FuncScheduleSpec *spec = unlocked_spec(tree, func_idx, ScheduleLock::Stages);
    StageScheduleSpec *st = spec != nullptr ? find_stage_spec(*spec, stage_idx) : nullptr;
    if (st == nullptr) {
        return false;
    }
    st->prefetches.push_back(std::move(prefetch));
    return true;
}

bool place_root_keep_loops(ScheduleTree &tree,
                           const FuncGraphInfo &dag,
                           int func_idx,
                           bool parallelize_outermost) {
    FuncScheduleSpec *spec = unlocked_spec(tree, dag, func_idx, ScheduleLock::Placement);
    if (spec == nullptr) {
        return false;
    }
    spec->placement = PlacementKind::ComputeRoot;
    spec->clear_anchors();
    spec->hoist_storage = false;
    if (!spec->has_lock(ScheduleLock::Storage)) {
        spec->fold_storage.reset();
        spec->memory_type = MemoryType::Auto;
    }
    if (!parallelize_outermost || spec->has_lock(ScheduleLock::Stages) || spec->stages.empty() ||
        spec->stages[0].reorder_vars.empty()) {
        return true;
    }
    StageScheduleSpec &st0 = spec->stages[0];
    const std::string &outermost = st0.reorder_vars.back();
    auto it = std::find_if(st0.bindings.begin(), st0.bindings.end(),
                           [&](const LoopBinding &lb) { return lb.var == outermost; });
    if (it == st0.bindings.end()) {
        st0.bindings.push_back(LoopBinding{outermost, LoopAnnotation::Parallel, false});
    } else if (it->annotation == LoopAnnotation::Serial) {
        it->annotation = LoopAnnotation::Parallel;
    }
    return true;
}

void clear_compute_with_links(ScheduleTree &tree, const std::string &func_name) {
    for (FuncScheduleSpec &fs : tree.funcs) {
        if (fs.func_name == func_name || fs.compute_with_func == func_name) {
            fs.compute_with_func.clear();
            fs.compute_with_var.clear();
        }
    }
}

FuncBitSet compute_anchored_func_mask(const FuncGraphInfo &dag, const ScheduleTree &tree) {
    FuncBitSet mask(dag.nodes.size());
    auto mark = [&](const std::string &name) {
        if (!name.empty()) {
            const FuncId id = dag.find_node_index(name);
            if (id != kInvalidFuncId) {
                mask.set(id);
            }
        }
    };
    for (const FuncScheduleSpec &fs : tree.funcs) {
        mark(fs.compute_at_func);
        mark(fs.store_at_func);
        mark(fs.compute_with_func);
        for (const StagingSpec &vn : fs.stagings) {
            mark(vn.kind == StagingKind::SelfWrapRoot ? vn.anchor_func : vn.effective_anchor_func());
            mark(vn.compute_with_peer_func);
        }
        for (const StageScheduleSpec &st : fs.stages) {
            for (const PrefetchSpec &pf : st.prefetches) {
                mark(pf.target_func);
            }
        }
    }
    return mask;
}

FuncBitSet compute_attached_host_mask(const FuncGraphInfo &dag, const ScheduleTree &tree) {
    FuncBitSet mask(dag.nodes.size());
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (!fs.compute_at_func.empty() && fs.compute_at_func != fs.func_name) {
            const FuncId id = dag.find_node_index(fs.compute_at_func);
            if (id != kInvalidFuncId) {
                mask.set(id);
            }
        }
        if (!fs.store_at_func.empty() && fs.store_at_func != fs.func_name) {
            const FuncId id = dag.find_node_index(fs.store_at_func);
            if (id != kInvalidFuncId) {
                mask.set(id);
            }
        }
    }
    return mask;
}

bool is_var_referenced_externally(const ScheduleTree &tree,
                                  const std::string &func_name,
                                  const std::string &var_name) {
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if ((fs.compute_at_func == func_name && fs.compute_at_var == var_name) ||
            (fs.store_at_func == func_name && fs.store_at_var == var_name) ||
            (fs.compute_with_func == func_name && fs.compute_with_var == var_name)) {
            return true;
        }
    }
    return false;
}

bool has_upstream_attached_producers(const ScheduleTree &tree, const std::string &func_name) {
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (fs.func_name != func_name &&
            (fs.compute_at_func == func_name || fs.store_at_func == func_name)) {
            return true;
        }
    }
    return false;
}

LoopAnnotation get_loop_annotation(const StageScheduleSpec &st, const std::string &var) {
    for (const LoopBinding &lb : st.bindings) {
        if (lb.var == var) {
            return lb.annotation;
        }
    }
    return LoopAnnotation::Serial;
}

void set_loop_annotation(StageScheduleSpec &st,
                         const std::string &var,
                         LoopAnnotation ann,
                         bool is_rvar) {
    for (LoopBinding &lb : st.bindings) {
        if (lb.var == var) {
            lb.annotation = ann;
            return;
        }
    }
    st.bindings.push_back(LoopBinding{var, ann, is_rvar});
}

bool is_fused_source_var(const StageScheduleSpec &st, const std::string &var) {
    for (const FuseDirective &fd : st.fuses) {
        if (fd.var1 == var || fd.var2 == var) {
            return true;
        }
    }
    return false;
}

void split_loop_in_place(StageScheduleSpec &st,
                         const std::string &var,
                         const std::string &outer,
                         const std::string &inner,
                         int factor,
                         TailStrategy tail,
                         bool is_rvar) {
    st.splits.push_back(SplitDirective{var, outer, inner, factor, tail, is_rvar});
    std::vector<std::string> order;
    order.reserve(st.reorder_vars.size() + 1);
    for (const std::string &v : st.reorder_vars) {
        if (v == var) {
            order.push_back(inner);
            order.push_back(outer);
        } else {
            order.push_back(v);
        }
    }
    st.reorder_vars = std::move(order);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
