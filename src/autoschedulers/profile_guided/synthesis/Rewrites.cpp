#include "synthesis/Rewrites.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "schedule/Guards.h"
#include "schedule/State.h"

#include <algorithm>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

bool valid_func_slot(const ScheduleTree &tree, const FuncGraphInfo &dag, int func_idx) {
    return func_idx >= 0 &&
           static_cast<size_t>(func_idx) < tree.funcs.size() &&
           static_cast<size_t>(func_idx) < dag.nodes.size();
}

}  // namespace

bool inline_func(ScheduleTree &tree, const FuncGraphInfo &dag, int func_idx) {
    if (!valid_func_slot(tree, dag, func_idx)) {
        return false;
    }
    const FuncNode &node = dag.nodes[static_cast<size_t>(func_idx)];
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (node.is_output || is_extern_func(node) || !can_inline_func(node) ||
        spec.has_lock(ScheduleLock::Placement) || !nothing_anchored_to(tree, node.name)) {
        return false;
    }
    spec.placement = PlacementKind::ComputeInline;
    spec.compute_at_func.clear();
    spec.compute_at_var.clear();
    spec.store_at_func.clear();
    spec.store_at_var.clear();
    spec.hoist_storage = false;
    spec.fold_storage.reset();
    spec.stages.clear();
    return true;
}

bool materialize_root(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      const TraceReport *trace,
                      const Target &target,
                      const HardwareProfile &hw,
                      const GrammarConfig &gtune,
                      int func_idx) {
    if (!valid_func_slot(tree, dag, func_idx)) {
        return false;
    }
    const FuncNode &node = dag.nodes[static_cast<size_t>(func_idx)];
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (spec.has_lock(ScheduleLock::Placement)) {
        return false;
    }
    const uint32_t saved_lock = spec.lock_mask;
    spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
    spec.lock_mask = saved_lock;
    return true;
}

bool attach_compute_at(ScheduleTree &tree,
                       const FuncGraphInfo &dag,
                       int func_idx,
                       const std::string &host_func,
                       const std::string &at_var,
                       MemoryType mem_type,
                       bool hoist_storage) {
    if (!valid_func_slot(tree, dag, func_idx) || host_func.empty() || at_var.empty()) {
        return false;
    }
    const FuncNode &node = dag.nodes[static_cast<size_t>(func_idx)];
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (node.is_output || is_extern_func(node) || spec.has_lock(ScheduleLock::Placement) ||
        !nothing_anchored_to(tree, node.name)) {
        return false;
    }
    const bool moved = (spec.placement != PlacementKind::ComputeAt ||
                        spec.compute_at_func != host_func || spec.compute_at_var != at_var);
    spec.placement = PlacementKind::ComputeAt;
    spec.compute_at_func = host_func;
    spec.compute_at_var = at_var;
    spec.store_at_func.clear();
    spec.store_at_var.clear();
    spec.fold_storage.reset();
    if (moved) {
        spec.bound_extents.clear();
    }
    spec.hoist_storage = hoist_storage;
    if (!spec.has_lock(ScheduleLock::Storage)) {
        spec.memory_type = mem_type;
    }
    return true;
}

bool attach_sliding_ring(ScheduleTree &tree,
                         const FuncGraphInfo &dag,
                         int func_idx,
                         const std::string &host_func,
                         const std::string &store_var,
                         const std::string &compute_var,
                         const std::string &fold_dim,
                         int fold_factor) {
    if (!valid_func_slot(tree, dag, func_idx) || host_func.empty() ||
        store_var.empty() || compute_var.empty() || store_var == compute_var) {
        return false;
    }
    const FuncNode &node = dag.nodes[static_cast<size_t>(func_idx)];
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (node.is_output || is_extern_func(node) || spec.has_lock(ScheduleLock::Placement) ||
        !nothing_anchored_to(tree, node.name)) {
        return false;
    }
    spec.placement = PlacementKind::StoreAtComputeAt;
    spec.store_at_func = host_func;
    spec.store_at_var = store_var;
    spec.compute_at_func = host_func;
    spec.compute_at_var = compute_var;
    spec.bound_extents.clear();
    spec.hoist_storage = true;
    if (!spec.has_lock(ScheduleLock::Storage)) {
        spec.memory_type = MemoryType::Auto;
        if (!fold_dim.empty() && fold_factor >= 2) {
            spec.fold_storage = StorageFoldSpec{fold_dim, fold_factor, true};
        }
    }
    return true;
}

bool split_clone_cone(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      int func_idx,
                      const std::vector<std::string> &consumers,
                      const std::string &anchor_func,
                      const std::string &compute_var,
                      const std::string &store_var,
                      MemoryType mem_type,
                      int vec_lanes,
                      bool hoist_storage) {
    if (!valid_func_slot(tree, dag, func_idx) || consumers.empty() ||
        anchor_func.empty() || compute_var.empty()) {
        return false;
    }
    const FuncNode &node = dag.nodes[static_cast<size_t>(func_idx)];
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (node.is_output || is_extern_func(node) || spec.has_lock(ScheduleLock::Placement) ||
        consumers.size() >= node.consumers.size()) {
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
    vn.bx = 16;
    vn.by = 8;
    spec.stagings.push_back(std::move(vn));
    return true;
}

bool wrap_stage_edge(ScheduleTree &tree,
                     const FuncGraphInfo &dag,
                     int func_idx,
                     StagingSpec wrap_spec) {
    if (!valid_func_slot(tree, dag, func_idx)) {
        return false;
    }
    const FuncNode &node = dag.nodes[static_cast<size_t>(func_idx)];
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (is_extern_func(node) || spec.has_lock(ScheduleLock::Placement)) {
        return false;
    }
    wrap_spec.kind = StagingKind::WrapEdge;
    spec.stagings.push_back(std::move(wrap_spec));
    return true;
}

bool self_wrap_scatter(ScheduleTree &tree,
                       const FuncGraphInfo &dag,
                       int func_idx,
                       const std::string &outer_var,
                       MemoryType mem_type,
                       int vec_lanes) {
    if (!valid_func_slot(tree, dag, func_idx) || outer_var.empty()) {
        return false;
    }
    const FuncNode &node = dag.nodes[static_cast<size_t>(func_idx)];
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (node.is_output || is_extern_func(node) || spec.has_lock(ScheduleLock::Placement) ||
        spec.placement != PlacementKind::ComputeRoot) {
        return false;
    }
    StagingSpec vn;
    vn.kind = StagingKind::SelfWrapRoot;
    vn.consumer_funcs = node.consumers;
    vn.compute_at_var = outer_var;
    vn.memory_type = mem_type;
    vn.vec_lanes = std::max(1, vec_lanes);
    spec.stagings.push_back(std::move(vn));
    return true;
}

bool factor_reduction(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      int func_idx,
                      int stage_idx,
                      const std::string &rvar_name,
                      int factor,
                      bool vectorize_intermediate) {
    if (!valid_func_slot(tree, dag, func_idx) || stage_idx < 1 ||
        rvar_name.empty() || factor < 2) {
        return false;
    }
    const FuncNode &node = dag.nodes[static_cast<size_t>(func_idx)];
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (spec.has_lock(ScheduleLock::Stages)) {
        return false;
    }
    const AssocCheckInfo assoc = check_update_associativity(node, stage_idx);
    if (!assoc.associative) {
        return false;
    }
    StageScheduleSpec *target_st = find_stage_spec(spec, stage_idx);
    if (target_st == nullptr) {
        spec.stages.push_back(StageScheduleSpec{stage_idx});
        target_st = &spec.stages.back();
    }
    target_st->splits.erase(
        std::remove_if(target_st->splits.begin(), target_st->splits.end(),
                       [](const SplitDirective &sp) { return sp.is_rvar; }),
        target_st->splits.end());
    target_st->reorder_vars.clear();
    target_st->bindings.erase(
        std::remove_if(target_st->bindings.begin(), target_st->bindings.end(),
                       [](const LoopBinding &lb) { return lb.is_rvar; }),
        target_st->bindings.end());
    target_st->rfactor.enabled = true;
    target_st->rfactor.rvar_name = rvar_name;
    target_st->rfactor.outer_rvar_name = "pg_rf_o";
    target_st->rfactor.inner_rvar_name = "pg_rf_i";
    target_st->rfactor.helper_var_name = "pg_rf_u";
    target_st->rfactor.factor = factor;
    target_st->rfactor.vectorize_intermediate = vectorize_intermediate;
    return true;
}

bool tile_and_order_stage(ScheduleTree &tree,
                          const FuncGraphInfo &dag,
                          int func_idx,
                          StageScheduleSpec stage_plan) {
    if (!valid_func_slot(tree, dag, func_idx)) {
        return false;
    }
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (spec.has_lock(ScheduleLock::Stages)) {
        return false;
    }
    for (StageScheduleSpec &st : spec.stages) {
        if (st.stage_index == stage_plan.stage_index) {
            st = std::move(stage_plan);
            return true;
        }
    }
    spec.stages.push_back(std::move(stage_plan));
    return true;
}

bool bind_execution_unit(ScheduleTree &tree,
                         int func_idx,
                         int stage_idx,
                         const std::vector<LoopBinding> &bindings,
                         const std::vector<TargetDirective> &stage_directives,
                         const std::vector<TargetDirective> &func_directives,
                         MemoryType mem_override) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= tree.funcs.size()) {
        return false;
    }
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    const bool touches_stages = !bindings.empty() || !stage_directives.empty();
    const bool touches_storage = mem_override != MemoryType::Auto || !func_directives.empty();
    if (touches_stages && spec.has_lock(ScheduleLock::Stages)) {
        return false;
    }
    if (touches_storage && spec.has_lock(ScheduleLock::Storage)) {
        return false;
    }
    if (mem_override != MemoryType::Auto) {
        spec.memory_type = mem_override;
    }
    for (const TargetDirective &fd : func_directives) {
        spec.target_directives.push_back(fd);
        if (fd.kind == TargetDirectiveKind::CUDAMaxRegisters && fd.int_value > 0) {
            spec.gpu_max_registers = fd.int_value;
        }
    }
    if (!touches_stages) {
        return touches_storage;
    }
    for (StageScheduleSpec &st : spec.stages) {
        if (st.stage_index == stage_idx) {
            if (!bindings.empty()) {
                st.bindings = bindings;
            }
            for (const TargetDirective &sd : stage_directives) {
                st.target_directives.push_back(sd);
                if (sd.kind == TargetDirectiveKind::SMEStreaming && !sd.var_name.empty()) {
                    st.sme_streaming_var = sd.var_name;
                }
            }
            return true;
        }
    }
    return false;
}

bool align_and_order_storage(ScheduleTree &tree,
                             int func_idx,
                             const std::vector<std::string> &storage_order,
                             const std::string &align_dim,
                             int align_modulus,
                             bool reset_storage_order,
                             bool clear_alignment) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= tree.funcs.size()) {
        return false;
    }
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (spec.has_lock(ScheduleLock::Storage)) {
        return false;
    }
    if (reset_storage_order) {
        spec.storage_order.clear();
    } else if (!storage_order.empty()) {
        spec.storage_order = storage_order;
    }
    if (clear_alignment) {
        spec.align_dim_var.clear();
        spec.align_modulus = 0;
    } else if (!align_dim.empty()) {
        spec.align_dim_var = align_dim;
        if (align_modulus >= 2) {
            spec.align_modulus = align_modulus;
        }
    }
    return true;
}

bool synthesize_guards(ScheduleTree &tree,
                       const FuncGraphInfo &dag,
                       const GrammarConfig &gtune) {
    const uint64_t before = tree.structural_hash();
    synthesize_fast_path_guards(tree, dag, gtune);
    return tree.structural_hash() != before;
}

bool update_stage_split_factor(ScheduleTree &tree,
                               int func_idx,
                               int stage_idx,
                               size_t split_idx,
                               int new_factor,
                               int FuncScheduleSpec::*tile_field,
                               const std::string &fold_dim) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= tree.funcs.size() || new_factor < 1) {
        return false;
    }
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (spec.has_lock(ScheduleLock::Stages) || spec.has_lock(ScheduleLock::SplitFactors)) {
        return false;
    }
    StageScheduleSpec *st = find_stage_spec(spec, stage_idx);
    if (st == nullptr || split_idx >= st->splits.size()) {
        return false;
    }
    const int old_factor = st->splits[split_idx].factor;
    st->splits[split_idx].factor = new_factor;
    if (tile_field != nullptr) {
        spec.*tile_field = new_factor;
    }
    if (!spec.has_lock(ScheduleLock::Storage)) {
        if (new_factor > old_factor && spec.memory_type == MemoryType::Stack) {
            spec.memory_type = MemoryType::Auto;
        }
        if (!fold_dim.empty() && spec.fold_storage.has_value() &&
            spec.fold_storage->dim_var == fold_dim && spec.fold_storage->factor > 0) {
            spec.fold_storage->factor = (std::max)(spec.fold_storage->factor, new_factor * 2);
        }
    }
    return true;
}

bool set_func_never_partition(ScheduleTree &tree, int func_idx, bool value) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= tree.funcs.size()) {
        return false;
    }
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (spec.has_lock(ScheduleLock::Stages)) {
        return false;
    }
    spec.never_partition_all = value;
    return true;
}

bool add_stage_prefetch(ScheduleTree &tree, int func_idx, int stage_idx, PrefetchSpec prefetch) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= tree.funcs.size()) {
        return false;
    }
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (spec.has_lock(ScheduleLock::Stages)) {
        return false;
    }
    StageScheduleSpec *st = find_stage_spec(spec, stage_idx);
    if (st == nullptr) {
        return false;
    }
    st->prefetches.push_back(std::move(prefetch));
    return true;
}

bool hoist_to_root_preserving_stages(ScheduleTree &tree,
                                     const FuncGraphInfo &dag,
                                     int func_idx,
                                     bool parallelize_outermost) {
    if (!valid_func_slot(tree, dag, func_idx)) {
        return false;
    }
    FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(func_idx)];
    if (spec.has_lock(ScheduleLock::Placement)) {
        return false;
    }
    spec.placement = PlacementKind::ComputeRoot;
    spec.compute_at_func.clear();
    spec.compute_at_var.clear();
    spec.store_at_func.clear();
    spec.store_at_var.clear();
    spec.hoist_storage = false;
    if (!spec.has_lock(ScheduleLock::Storage)) {
        spec.fold_storage.reset();
        spec.memory_type = MemoryType::Auto;
    }
    if (parallelize_outermost && !spec.has_lock(ScheduleLock::Stages) && !spec.stages.empty() &&
        !spec.stages[0].reorder_vars.empty()) {
        const std::string &outermost = spec.stages[0].reorder_vars.back();
        bool found = false;
        for (LoopBinding &lb : spec.stages[0].bindings) {
            if (lb.var == outermost) {
                found = true;
                if (lb.annotation == LoopAnnotation::Serial) {
                    lb.annotation = LoopAnnotation::Parallel;
                }
                break;
            }
        }
        if (!found) {
            spec.stages[0].bindings.push_back(LoopBinding{outermost, LoopAnnotation::Parallel, false});
        }
    }
    return true;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
