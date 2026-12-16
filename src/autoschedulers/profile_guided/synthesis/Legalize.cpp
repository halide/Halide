#include "synthesis/Legalize.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "hardware/Model.h"
#include "schedule/Directives.h"
#include "schedule/Simulation.h"
#include "synthesis/Tiling.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Returns true if a directed producer->consumer dependency path exists from `src_idx` to `dst_idx`.
// Inputs: `dag`, `src_idx`, `dst_idx`. Outputs: bool. Side effects: none.
bool has_transitive_path(const FuncGraphInfo &dag, int src_idx, int dst_idx) {
    if (src_idx == dst_idx) {
        return true;
    }
    std::vector<uint8_t> visited(dag.nodes.size(), 0);
    std::vector<int> stack = {src_idx};
    visited[src_idx] = 1;
    while (!stack.empty()) {
        const int u = stack.back();
        stack.pop_back();
        for (const std::string &cname : dag.nodes[u].consumers) {
            const FuncNode *cn = dag.find_node(cname);
            if (cn == nullptr) {
                continue;
            }
            if (cn->topo_index == dst_idx) {
                return true;
            }
            if (cn->topo_index >= 0 && cn->topo_index < static_cast<int>(dag.nodes.size()) &&
                !visited[cn->topo_index]) {
                visited[cn->topo_index] = 1;
                stack.push_back(cn->topo_index);
            }
        }
    }
    return false;
}

// Drops every bound in `bounds` on `node` smaller than the region Halide requires for `node`
// at loop `at_var` of `site` (the union over every `site` stage that owns the loop). When `node`
// also has realized read sites in other Funcs nested inside `site`, `required_producer_box_at`
// cannot bound those indirect reads safely, so drop all `bound_extents` hints rather than risking
// an under-bounded `AllocationBoundsInference` failure.
void drop_bounds_not_covering_site(std::vector<BoundExtentSpec> &bounds,
                                   const ScheduleTree &tree,
                                   const FuncGraphInfo &dag,
                                   const TraceReport *trace,
                                   const FuncNode &node,
                                   const std::string &site_func,
                                   const std::string &at_var) {
    const FuncNode *site = dag.find_node(site_func);
    if (site == nullptr || site->topo_index < 0 ||
        site->topo_index >= static_cast<int>(tree.funcs.size())) {
        return;
    }
    const auto read_sites = collect_effective_read_sites(dag, tree, node.topo_index);
    for (const auto &[c_idx, _] : read_sites) {
        if (c_idx != site->topo_index) {
            bounds.clear();
            return;
        }
    }
    const std::vector<int64_t> required =
        required_producer_box_at(dag, trace, node, *site, tree.funcs[site->topo_index], at_var);
    if (!required.empty()) {
        drop_uncovering_bounds(bounds, node, required);
    }
}

// `.bound_extent()` is attached at placement time from the footprint the placement rule assumed;
// any later change to the anchor's loops (or a mis-modeled anchor box) leaves a bound that no longer
// covers the region Halide requires at the compute_at site, which fails compilation. Re-derives the
// required region from the final anchor loop nest and drops every bound smaller than it. Dropping a
// bound never invalidates a schedule; it only removes a constant-extent hint. `WrapEdge`
// register-staging bounds are checked the same way against their single consumer's loop
// `reg_compute_at_var`, since stale ones fail `AllocationBoundsInference` inside GPU kernels.
// Returns the constant extent of the first `GPUThread`/`GPULane` binding in `st`, `0` if that
// binding has an unknown/unbounded extent, or `-1` if `st` binds no GPU thread/lane loop.
int first_gpu_thread_extent(const StageScheduleSpec &st) {
    for (const LoopBinding &lb : st.bindings) {
        if (lb.annotation != LoopAnnotation::GPUThread && lb.annotation != LoopAnnotation::GPULane) {
            continue;
        }
        int ext = 0;
        for (const SplitDirective &sp : st.splits) {
            if (sp.inner_var == lb.var) {
                ext = sp.factor;
                break;
            }
        }
        if (ext == 0) {
            for (const SplitDirective &sp_in : st.splits) {
                if (sp_in.outer_var == lb.var && sp_in.factor >= 1) {
                    for (const SplitDirective &sp_out : st.splits) {
                        if (sp_out.inner_var == sp_in.old_var) {
                            ext = sp_out.factor / sp_in.factor;
                            break;
                        }
                    }
                    if (ext > 0) break;
                }
            }
        }
        return ext;
    }
    return -1;
}

// Halide requires `gpu_lanes` (`__thread_id_x`) to have extent <= warp_width across the entire
// kernel, including any nested `GPUShared` producers sharing that block and all stages merged
// into a single kernel by `SelfWrapRoot`. Downgrade `GPULane` to `GPUThread` whenever any stage
// in the same kernel widens the first `GPUThread` axis past `warp_width`.
void sanitize_gpu_lane_extents(ScheduleTree &tree,
                               const FuncGraphInfo &dag,
                               const HardwareModel &hw_model) {
    if (!hw_model.caps.is_gpu) {
        return;
    }
    const int warp = (std::max)(1, hw_model.caps.warp_width);
    std::set<std::string> hosts_over_warp;
    for (FuncScheduleSpec &fs : tree.funcs) {
        if (fs.placement == PlacementKind::ComputeInline || fs.stages.empty()) {
            continue;
        }
        const bool is_attached =
            (fs.placement == PlacementKind::ComputeAt || fs.placement == PlacementKind::StoreAtComputeAt) &&
            !fs.compute_at_func.empty();
        const bool has_self_wrap = std::any_of(
            fs.stagings.begin(), fs.stagings.end(),
            [](const StagingSpec &vn) { return vn.kind == StagingKind::SelfWrapRoot; });
        for (StageScheduleSpec &st : fs.stages) {
            const int ext = first_gpu_thread_extent(st);
            if (ext < 0) {
                continue;
            }
            if (ext == 0 || ext > warp) {
                if (is_attached) {
                    hosts_over_warp.insert(fs.compute_at_func);
                }
                if (has_self_wrap) {
                    hosts_over_warp.insert(fs.func_name);
                }
                for (LoopBinding &lb : st.bindings) {
                    if (lb.annotation == LoopAnnotation::GPULane) {
                        lb.annotation = LoopAnnotation::GPUThread;
                    }
                }
            }
        }
        if (has_self_wrap) {
            for (const StagingSpec &vn : fs.stagings) {
                if (vn.kind == StagingKind::SelfWrapRoot && vn.bx > warp) {
                    hosts_over_warp.insert(fs.func_name);
                }
            }
        }
    }
    if (hosts_over_warp.empty()) {
        return;
    }
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &fs = tree.funcs[i];
        if (hosts_over_warp.count(fs.func_name) == 0) {
            continue;
        }
        for (StageScheduleSpec &st : fs.stages) {
            for (LoopBinding &lb : st.bindings) {
                if (lb.annotation == LoopAnnotation::GPULane) {
                    lb.annotation = LoopAnnotation::GPUThread;
                }
            }
        }
    }
}

// `MemoryType::Tile` MMA lowering (`ExtractWMMAOperations` / `ExtractTileOperations`) rejects
// stores with runtime tail predicates. If a `Tile` Func's anchor or update RVar lacks constant
// tile-divisible bounds, demote the `Tile` allocation and rebuild its stages safely.
void sanitize_tile_memory_allocations(ScheduleTree &tree,
                                      const FuncGraphInfo &dag,
                                      const TraceReport *trace,
                                      const Target &target,
                                      const HardwareProfile &hw,
                                      const GrammarConfig &gtune) {
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &fs = tree.funcs[i];
        if (fs.memory_type != MemoryType::Tile) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        const FuncNode *anchor = fs.compute_at_func.empty() ? nullptr : dag.find_node(fs.compute_at_func);
        bool tile_bounds_ok = (anchor != nullptr && anchor->root_bounds.size() >= 2 &&
                               anchor->root_bounds[0].is_constant && anchor->root_bounds[1].is_constant &&
                               node.stages.size() >= 2 && !node.stages[1].rvars.empty() &&
                               node.stages[1].rvars[0].is_constant);
        if (tile_bounds_ok) {
            if (const FuncScheduleSpec *aspec = tree.find_func(anchor->name);
                aspec != nullptr && !aspec->stages.empty()) {
                for (const SplitDirective &sp : aspec->stages[0].splits) {
                    if (sp.is_rvar || sp.factor <= 1) continue;
                    if (sp.old_var == anchor->root_bounds[0].var &&
                        (anchor->root_bounds[0].extent_est % sp.factor) != 0) {
                        tile_bounds_ok = false;
                    }
                    if (sp.old_var == anchor->root_bounds[1].var &&
                        (anchor->root_bounds[1].extent_est % sp.factor) != 0) {
                        tile_bounds_ok = false;
                    }
                }
            }
            for (const StageScheduleSpec &st : fs.stages) {
                for (const SplitDirective &sp : st.splits) {
                    if (sp.is_rvar && sp.factor > 1 &&
                        sp.old_var == node.stages[1].rvars[0].var &&
                        (node.stages[1].rvars[0].extent_est % sp.factor) != 0) {
                        tile_bounds_ok = false;
                    }
                }
            }
        }
        if (!tile_bounds_ok) {
            fs = build_safe_root_func_spec(node, trace, target, hw, gtune);
        }
    }
}

void drop_bounds_not_covering_compute_site(ScheduleTree &tree,
                                           const FuncGraphInfo &dag,
                                           const TraceReport *trace) {
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &spec = tree.funcs[i];
        const FuncNode &node = dag.nodes[i];
        if (!spec.bound_extents.empty() && !spec.compute_at_func.empty() &&
            (spec.placement == PlacementKind::ComputeAt ||
             spec.placement == PlacementKind::StoreAtComputeAt)) {
            drop_bounds_not_covering_site(spec.bound_extents, tree, dag, trace, node,
                                          spec.compute_at_func, spec.compute_at_var);
        }
        for (StagingSpec &vn : spec.stagings) {
            if (vn.kind == StagingKind::WrapEdge && vn.stage_loads_in_registers &&
                !vn.bound_extents.empty()) {
                const std::string site_fn =
                    vn.consumer_funcs.size() == 1 ? vn.consumer_funcs[0] : vn.effective_anchor_func();
                const std::string site_var =
                    !vn.reg_compute_at_var.empty() ? vn.reg_compute_at_var : vn.compute_at_var;
                if (!site_fn.empty() && !site_var.empty()) {
                    drop_bounds_not_covering_site(vn.bound_extents, tree, dag, trace, node,
                                                  site_fn, site_var);
                }
            }
        }
    }
}

// Returns true if `node` is a single-stage, non-output, non-extern, non-async Func with no child
// computed/stored inside it and a placement eligible for `compute_with` fusion.
// Inputs: `node`, `spec`, `has_child_computed_at`. Outputs: bool. Side effects: none.
bool is_eligible_for_compute_with(const FuncNode &node,
                                  const FuncScheduleSpec &spec,
                                  const std::set<std::string> &has_child_computed_at) {
    if (node.is_output || is_extern_func(node) || num_func_stages(node) != 1 || spec.async_producer) {
        return false;
    }
    if (spec.stages.size() != 1 || has_child_computed_at.count(node.name) > 0) {
        return false;
    }
    return spec.placement == PlacementKind::ComputeRoot ||
           spec.placement == PlacementKind::ComputeAt ||
           spec.placement == PlacementKind::StoreAtComputeAt;
}

bool is_nested_placement(const FuncScheduleSpec &spec) {
    return spec.placement == PlacementKind::ComputeAt ||
           spec.placement == PlacementKind::StoreAtComputeAt;
}

// Returns true if `sa` and `sb` are both `ComputeRoot`, or both nested at the same
// `(compute_at_func, compute_at_var)` loop.
bool share_compute_site(const FuncScheduleSpec &sa, const FuncScheduleSpec &sb) {
    if (sa.placement == PlacementKind::ComputeRoot && sb.placement == PlacementKind::ComputeRoot) {
        return true;
    }
    return is_nested_placement(sa) && is_nested_placement(sb) &&
           sa.compute_at_func == sb.compute_at_func &&
           sa.compute_at_var == sb.compute_at_var;
}

// Returns true if two simulated loops have the same variable name, annotation, and RVar flag.
bool same_loop_shape(const SimulatedLoop &a, const SimulatedLoop &b) {
    return a.var == b.var && a.annotation == b.annotation && a.is_rvar == b.is_rvar;
}

// Returns true if `na` and `nb` read from at least one common producer Func.
// Inputs: `na`, `nb`. Outputs: bool. Side effects: none.
bool shares_common_producer(const FuncNode &na, const FuncNode &nb) {
    for (const std::string &pa : na.producers) {
        if (std::find(nb.producers.begin(), nb.producers.end(), pa) != nb.producers.end()) {
            return true;
        }
    }
    return false;
}

// Returns true if `sta` and `stb` have equal fuse counts and identical split directives.
// Inputs: `sta`, `stb`. Outputs: bool. Side effects: none.
bool have_matching_split_specs(const StageScheduleSpec &sta, const StageScheduleSpec &stb) {
    if (sta.splits.size() != stb.splits.size() || sta.fuses.size() != stb.fuses.size()) {
        return false;
    }
    for (size_t k = 0; k < sta.splits.size(); ++k) {
        if (sta.splits[k].old_var != stb.splits[k].old_var ||
            sta.splits[k].outer_var != stb.splits[k].outer_var ||
            sta.splits[k].inner_var != stb.splits[k].inner_var ||
            sta.splits[k].factor != stb.splits[k].factor) {
            return false;
        }
    }
    for (size_t k = 0; k < sta.fuses.size(); ++k) {
        if (sta.fuses[k].var1 != stb.fuses[k].var1 ||
            sta.fuses[k].var2 != stb.fuses[k].var2 ||
            sta.fuses[k].fused_var != stb.fuses[k].fused_var) {
            return false;
        }
    }
    return true;
}

// Returns true if both simulated stages are valid, contain at least two loops, and match
// in loop variable names, annotations, and RVar flags at every level.
// Inputs: `sim_a`, `sim_b`. Outputs: bool. Side effects: none.
bool have_identical_simulated_loops(const SimulatedStage &sim_a, const SimulatedStage &sim_b) {
    if (!sim_a.valid || !sim_b.valid ||
        sim_a.inner_to_outer.size() != sim_b.inner_to_outer.size() ||
        sim_a.inner_to_outer.size() < 2) {
        return false;
    }
    for (size_t k = 0; k < sim_a.inner_to_outer.size(); ++k) {
        if (!same_loop_shape(sim_a.inner_to_outer[k], sim_b.inner_to_outer[k])) {
            return false;
        }
    }
    return true;
}

// Clears the storage directives (hoisting, async, memory type, layout, alignment, folding) that
// an `is_output` or inlined Func cannot carry.
void clear_storage_directives(FuncScheduleSpec &spec) {
    spec.hoist_storage = false;
    spec.async_producer = false;
    spec.memory_type = MemoryType::Auto;
    spec.storage_order.clear();
    spec.align_dim_var.clear();
    spec.align_modulus = 0;
    spec.fold_storage = std::nullopt;
}

// Clears every loop, placement-site, storage, and `compute_with` directive that only a realized
// Func can carry. Locks, guards, specializations, virtual nodes, and `est_*` annotations are kept.
void clear_materialization_fields(FuncScheduleSpec &spec) {
    spec.stages.clear();
    spec.clear_anchors();
    spec.target_directives.erase(
        std::remove_if(spec.target_directives.begin(), spec.target_directives.end(),
                       [](const TargetDirective &td) { return td.kind == TargetDirectiveKind::CUDAMaxRegisters; }),
        spec.target_directives.end());
    clear_storage_directives(spec);
    spec.compute_with_func.clear();
    spec.compute_with_var.clear();
    spec.tile_x = 1;
    spec.tile_y = 1;
    spec.unroll_factor = 1;
}

// Normalizes a Func's placement, storage layout, memory type, alignment, and folding
// directives against Halide invariants (externs, outputs, cuts, inline legality, and pure args).
// Inputs: `func_index`, `node`, `trace`, `target`, `hw`, `gtune`.
// Side effects: mutates `spec` in place (rebuilding to safe root if placement is illegal).
void normalize_func_placement_and_storage(int func_index,
                                          const FuncNode &node,
                                          const TraceReport *trace,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          const GrammarConfig &gtune,
                                          FuncScheduleSpec &spec) {
    spec.func_index = func_index;
    spec.func_name = node.name;

    if (is_extern_func(node)) {
        spec = FuncScheduleSpec{};
        spec.func_index = func_index;
        spec.func_name = node.name;
        spec.placement = PlacementKind::ComputeRoot;
        return;
    }

    // Enforce `ComputeRoot` on all structural cuts throughout baseline generation and Phase 2/3
    // isolated subgraph grafting, unlocking soft cuts (`!is_hard_semantic_cut_node`) only when
    // explicitly dissolved via whole-DAG `clone_in` (`SplitCone`).
    const bool has_split_cone = std::any_of(
        spec.stagings.begin(), spec.stagings.end(),
        [](const StagingSpec &vn) { return vn.kind == StagingKind::SplitCone; });
    const bool allow_soft_cut_clone_dissolution =
        (!is_hard_semantic_cut_node(node) && has_split_cone);
    if ((node.is_output || (node.is_structural_cut && !allow_soft_cut_clone_dissolution)) &&
        spec.placement != PlacementKind::ComputeRoot &&
        !spec.has_lock(ScheduleLock::Placement)) {
        spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
        return;
    }

    if (spec.placement == PlacementKind::ComputeInline) {
        if (!can_inline_func(node)) {
            spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
            return;
        }
        std::vector<StagingSpec> kept_vns;
        for (StagingSpec &vn : spec.stagings) {
            if (vn.kind == StagingKind::WrapEdge || vn.kind == StagingKind::SplitCone) {
                kept_vns.push_back(std::move(vn));
            }
        }
        clear_materialization_fields(spec);
        spec.stagings = std::move(kept_vns);
        return;
    }

    // Output Funcs bind to caller-owned external buffers, so layout/storage mutations are forbidden.
    if (node.is_output) {
        clear_storage_directives(spec);
    }

    const HardwareCapabilities target_caps = HardwareCapabilities::from_target(target);
    const TargetDirectiveRegistry &dir_reg = TargetDirectiveRegistry::instance();
    spec.target_directives.erase(
        std::remove_if(spec.target_directives.begin(), spec.target_directives.end(),
                       [&](const TargetDirective &td) {
                           const TargetDirectiveHandler *h = dir_reg.find(td.kind);
                           return h != nullptr && h->validate_func &&
                                  !h->validate_func(td, node.is_output, target_caps);
                       }),
        spec.target_directives.end());
    if (target_caps.is_gpu || !target_caps.supports_cpu_threads) {
        spec.async_producer = false;
    }

    if (spec.placement == PlacementKind::ComputeRoot) {
        spec.clear_anchors();
        spec.hoist_storage = false;
        spec.async_producer = false;
        spec.fold_storage = std::nullopt;
        if (spec.memory_type == MemoryType::GPUShared || spec.memory_type == MemoryType::Stack) {
            spec.memory_type = MemoryType::Auto;
        }
    }

    if (spec.placement == PlacementKind::StoreAtComputeAt &&
        spec.store_at_func == spec.compute_at_func &&
        spec.store_at_var == spec.compute_at_var) {
        spec.placement = PlacementKind::ComputeAt;
        spec.store_at_func.clear();
        spec.store_at_var.clear();
        spec.async_producer = false;
    }

    const std::vector<std::string> p_args = get_pure_storage_args(node);
    if (!spec.storage_order.empty()) {
        bool storage_ok = spec.storage_order.size() >= 2 && spec.storage_order.size() <= p_args.size();
        std::set<std::string> seen_s;
        for (const std::string &sv : spec.storage_order) {
            if (!seen_s.insert(sv).second ||
                std::find(p_args.begin(), p_args.end(), sv) == p_args.end()) {
                storage_ok = false;
                break;
            }
        }
        if (!storage_ok) {
            spec.storage_order.clear();
        }
    }
    if (!spec.align_dim_var.empty()) {
        if (spec.align_modulus < 2 ||
            std::find(p_args.begin(), p_args.end(), spec.align_dim_var) == p_args.end()) {
            spec.align_dim_var.clear();
            spec.align_modulus = 0;
        }
    }
    if (spec.fold_storage.has_value()) {
        if (spec.placement != PlacementKind::StoreAtComputeAt ||
            spec.fold_storage->factor < 2 ||
            std::find(p_args.begin(), p_args.end(), spec.fold_storage->dim_var) == p_args.end()) {
            spec.fold_storage = std::nullopt;
        }
    }
}

// Sanitizes GPU loop bindings on a nested stage (`comp_pos` inside `lcp`), rejecting illegal
// non-register/tile allocations inside `GPUThread` or `GPUShared` barriers inside nested RVars.
bool sanitize_gpu_nested_scope(const FuncGraphInfo &dag,
                               const ScheduleTree &tree,
                               const std::vector<ScopeEntry> &lcp,
                               int comp_pos,
                               FuncScheduleSpec &spec) {
    bool inside_gpu_block = false;
    bool inside_gpu_thread = false;
    for (int k = 0; k <= comp_pos; ++k) {
        if (lcp[k].annotation == LoopAnnotation::GPUBlock) {
            inside_gpu_block = true;
        }
        if (lcp[k].annotation == LoopAnnotation::GPUThread ||
            lcp[k].annotation == LoopAnnotation::GPULane) {
            inside_gpu_thread = true;
        }
    }
    if (inside_gpu_thread &&
        spec.memory_type != MemoryType::Register &&
        spec.memory_type != MemoryType::Tile) {
        // Non-register/tile allocations inside `GPUThread` force per-thread global scratch allocations on GPU.
        return false;
    }
    if (spec.memory_type == MemoryType::GPUShared && lcp[comp_pos].is_rvar) {
        const FuncNode *rv_owner = dag.find_node(lcp[comp_pos].func_name);
        if (!rv_owner || rv_owner->topo_index < 0 ||
            rv_owner->topo_index >= static_cast<int>(tree.funcs.size())) {
            return false;
        }
        const FuncScheduleSpec &rv_spec = tree.funcs[rv_owner->topo_index];
        if (rv_spec.placement != PlacementKind::ComputeRoot &&
            rv_spec.memory_type != MemoryType::Register &&
            rv_spec.memory_type != MemoryType::Tile) {
            return false;
        }
    }
    spec.never_partition_all = true;
    for (StageScheduleSpec &st : spec.stages) {
        for (LoopBinding &lb : st.bindings) {
            if (inside_gpu_block && lb.annotation == LoopAnnotation::GPUBlock) {
                lb.annotation = inside_gpu_thread ? LoopAnnotation::Serial : LoopAnnotation::GPUThread;
            }
            if (inside_gpu_thread &&
                (lb.annotation == LoopAnnotation::GPUThread ||
                 lb.annotation == LoopAnnotation::GPULane ||
                 lb.annotation == LoopAnnotation::Parallel)) {
                lb.annotation = LoopAnnotation::Serial;
            }
        }
    }
    return true;
}

// Verifies `ComputeAt` / `StoreAtComputeAt` placement against the longest common scope
// prefix of all effective consumer read sites, and demotes illegal nested GPU/CPU-parallel
// loop bindings on `spec`.
// Inputs: `dag`, `tree`, `func_idx`, `stage_scopes`, `target`.
// Side effects: sanitizes `spec` bindings/memory_type and populates `enclosing_prefix` when valid.
// Outputs: true if placement is valid (including `ComputeRoot`); false if it must be reset to root.
bool verify_lca_scope_and_sanitize_gpu_nesting(
    const FuncGraphInfo &dag,
    const ScheduleTree &tree,
    int func_idx,
    const std::vector<std::vector<std::vector<ScopeEntry>>> &stage_scopes,
    const Target &target,
    FuncScheduleSpec &spec,
    std::vector<ScopeEntry> &enclosing_prefix) {
    enclosing_prefix.clear();
    if (!is_nested_placement(spec)) {
        return true;
    }

    auto read_sites = collect_effective_read_sites(dag, tree, func_idx);
    if (read_sites.empty()) {
        return false;
    }

    const int n_funcs = static_cast<int>(dag.nodes.size());
    std::vector<std::vector<ScopeEntry>> paths;
    paths.reserve(read_sites.size());
    for (const auto &[c_idx, c_st] : read_sites) {
        if (c_idx < 0 || c_idx >= n_funcs || is_extern_func(dag.nodes[c_idx]) ||
            c_st < 0 || c_st >= static_cast<int>(stage_scopes[c_idx].size())) {
            return false;
        }
        paths.push_back(stage_scopes[c_idx][c_st]);
    }

    const std::vector<ScopeEntry> lcp = longest_common_scope_prefix(paths);
    int comp_pos = -1;
    int store_pos = -1;
    for (int k = 0; k < static_cast<int>(lcp.size()); ++k) {
        if (lcp[k].func_name == spec.compute_at_func && lcp[k].var_name == spec.compute_at_var) {
            comp_pos = k;
        }
        if (spec.placement == PlacementKind::StoreAtComputeAt &&
            lcp[k].func_name == spec.store_at_func && lcp[k].var_name == spec.store_at_var) {
            store_pos = k;
        }
    }
    if (comp_pos < 0) {
        return false;
    }

    if (spec.placement == PlacementKind::StoreAtComputeAt) {
        if (spec.store_at_func != spec.compute_at_func ||
            store_pos < 0 || store_pos >= comp_pos) {
            return false;
        }
        // Parallel loops between `store_at` and `compute_at` race on shared ring storage.
        for (int k = store_pos + 1; k <= comp_pos; ++k) {
            if (is_parallel_like_annotation(lcp[k].annotation)) {
                return false;
            }
        }
    }

    if (HardwareCapabilities::from_target(target).is_gpu) {
        if (!sanitize_gpu_nested_scope(dag, tree, lcp, comp_pos, spec)) {
            return false;
        }
    } else {
        const bool inside_cpu_par = std::any_of(
            lcp.begin(), lcp.begin() + comp_pos + 1,
            [](const ScopeEntry &se) { return se.annotation == LoopAnnotation::Parallel; });
        if (inside_cpu_par) {
            for (StageScheduleSpec &st : spec.stages) {
                for (LoopBinding &lb : st.bindings) {
                    if (lb.annotation == LoopAnnotation::Parallel) {
                        lb.annotation = LoopAnnotation::Serial;
                    }
                }
            }
        }
    }

    enclosing_prefix.assign(lcp.begin(), lcp.begin() + comp_pos + 1);
    return true;
}

// Checks that every stage in `spec.stages` has a valid index, simulates cleanly, obeys
// 3D GPU block/thread limits, and keeps CPU `Parallel` loops outermost.
// Inputs: `node`, `trace`, `target`, `spec`, `n_st`. Outputs: bool. Side effects: none.
bool are_func_stages_valid(const FuncNode &node,
                           const TraceReport *trace,
                           const HardwareModel &hw_model,
                           const FuncScheduleSpec &spec,
                           int n_st) {
    const bool is_gpu = hw_model.caps.is_gpu;
    for (const StageScheduleSpec &st : spec.stages) {
        if (st.stage_index < 0 || st.stage_index >= n_st) {
            return false;
        }
        SimulatedStage sim = simulate_stage_loops(node, trace, st);
        if (!sim.valid) {
            return false;
        }
        int n_blocks = 0;
        int n_threads = 0;
        bool seen_cpu_par = false;
        bool seen_gpu_block = false;
        bool seen_gpu_thread = false;
        bool seen_non_thread_after_thread = false;
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            const bool is_blk = (sl.annotation == LoopAnnotation::GPUBlock);
            const bool is_thr = (sl.annotation == LoopAnnotation::GPUThread ||
                                 sl.annotation == LoopAnnotation::GPULane);
            if (is_blk) {
                ++n_blocks;
                seen_gpu_block = true;
            } else if (is_thr) {
                ++n_threads;
                if (seen_gpu_block || seen_non_thread_after_thread) {
                    // GPUThread cannot appear outside GPUBlock or have Serial loops sandwiched between GPUThread loops.
                    return false;
                }
                seen_gpu_thread = true;
            } else {
                if (is_gpu && seen_gpu_block) {
                    // Non-GPUBlock loops outside or sandwiched between GPUBlock loops violate Halide's GPU nesting rules.
                    return false;
                }
                if (is_gpu && seen_gpu_thread) {
                    seen_non_thread_after_thread = true;
                }
            }
            if (!is_gpu) {
                if (sl.annotation == LoopAnnotation::Parallel) {
                    seen_cpu_par = true;
                } else if (seen_cpu_par) {
                    // Non-parallel loops outside a Parallel loop cause repeated thread-pool dispatch.
                    return false;
                }
            }
        }
        if (n_blocks > 3 || n_threads > 3 ||
            (is_gpu && spec.placement == PlacementKind::ComputeRoot && n_threads > 0 && n_blocks == 0)) {
            return false;
        }
    }
    return true;
}

// Validates all stages of `spec`; if any stage is illegal, rebuilds `spec` as a standalone
// safe `ComputeRoot` schedule and clears `enclosing_prefix`. Clamps tile/unroll metadata
// and populates `out_scopes` with each stage's outer-to-inner `ScopeEntry` path.
// Inputs: `node`, `trace`, `target`, `hw`, `hw_model` (built from `target` and `hw`), `gtune`.
// Side effects: may rebuild `spec`, clear `enclosing_prefix`, and populate `out_scopes`.
void validate_or_rebuild_func_stages(const FuncNode &node,
                                     const TraceReport *trace,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const HardwareModel &hw_model,
                                     const GrammarConfig &gtune,
                                     FuncScheduleSpec &spec,
                                     std::vector<ScopeEntry> &enclosing_prefix,
                                     std::vector<std::vector<ScopeEntry>> &out_scopes) {
    const int n_st = num_func_stages(node);
    const bool allow_sme = !hw_model.caps.is_gpu &&
                           hw_model.caps.find_unit("arm_sme2_streaming") != nullptr;
    auto is_legal_sme_var = [&](const StageScheduleSpec &st, const std::string &sme_var) {
        if (!allow_sme || sme_var.empty()) {
            return false;
        }
        SimulatedStage sim = simulate_stage_loops(node, trace, st);
        if (!sim.valid) {
            return false;
        }
        bool found_sme_var = (sme_var == "__outermost");
        bool illegal_inner_parallel = false;
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (sl.annotation == LoopAnnotation::Parallel && !found_sme_var) {
                illegal_inner_parallel = true;
            }
            if (sl.var == sme_var) {
                if (sl.annotation == LoopAnnotation::Parallel) {
                    illegal_inner_parallel = true;
                }
                found_sme_var = true;
            }
        }
        return found_sme_var && !illegal_inner_parallel;
    };
    for (StageScheduleSpec &st : spec.stages) {
        st.target_directives.erase(
            std::remove_if(st.target_directives.begin(), st.target_directives.end(),
                           [&](const TargetDirective &td) {
                               return td.kind == TargetDirectiveKind::SMEStreaming &&
                                      !is_legal_sme_var(st, td.var_name);
                           }),
            st.target_directives.end());
    }
    if (!are_func_stages_valid(node, trace, hw_model, spec, n_st)) {
        spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
        enclosing_prefix.clear();
    }

    spec.tile_x = (std::max)(1, spec.tile_x);
    spec.tile_y = (std::max)(1, spec.tile_y);
    spec.unroll_factor = (std::max)(1, spec.unroll_factor);

    out_scopes = build_stage_scope_paths(node, spec, trace, enclosing_prefix);
}

// Verifies that `sa`'s `compute_with` target exists, shares placement, is single-stage,
// and matches loop names, annotations, and RVar flags from `compute_with_var` outward.
// Inputs: `dag`, `tree`, `trace`, `func_idx`, `sa`. Outputs: bool. Side effects: none.
bool is_valid_compute_with_pair(const FuncGraphInfo &dag,
                                const ScheduleTree &tree,
                                const TraceReport *trace,
                                int func_idx,
                                const FuncScheduleSpec &sa) {
    const FuncNode *nb = dag.find_node(sa.compute_with_func);
    if (nb == nullptr || nb->topo_index == func_idx) {
        return false;
    }
    const FuncScheduleSpec &sb = tree.funcs[nb->topo_index];
    if (sa.async_producer || sb.async_producer) {
        return false;
    }
    if (!share_compute_site(sa, sb) || sa.stages.size() != 1 || sb.stages.size() != 1) {
        return false;
    }

    if (sa.stages[0].sme_streaming_var() != sb.stages[0].sme_streaming_var()) {
        return false;
    }
    SimulatedStage sim_a = simulate_stage_loops(dag.nodes[func_idx], trace, sa.stages[0]);
    SimulatedStage sim_b = simulate_stage_loops(*nb, trace, sb.stages[0]);
    if (!sim_a.valid || !sim_b.valid ||
        sim_a.inner_to_outer.size() != sim_b.inner_to_outer.size()) {
        return false;
    }

    int match_pos = -1;
    for (int k = 0; k < static_cast<int>(sim_a.inner_to_outer.size()); ++k) {
        if (sim_a.inner_to_outer[k].var == sa.compute_with_var) {
            match_pos = k;
        }
        if (match_pos >= 0 && !same_loop_shape(sim_a.inner_to_outer[k], sim_b.inner_to_outer[k])) {
            return false;
        }
    }
    return match_pos >= 0;
}

// Read-only inputs shared by the per-Func directive checks of `legalize_schedule`.
struct DirectiveCheckContext {
    const FuncGraphInfo &dag;
    const TraceReport *trace;
    const HardwareCapabilities &caps;
    // Outer-to-inner scope path of every stage of every realized Func (empty for inlined/extern Funcs).
    const std::vector<std::vector<std::vector<ScopeEntry>>> &stage_scopes;
};

// Returns true if any entry of any path in `paths` satisfies `pred`.
template<typename Pred>
bool scope_paths_contain(const std::vector<std::vector<ScopeEntry>> &paths, Pred pred) {
    for (const auto &path : paths) {
        for (const ScopeEntry &se : path) {
            if (pred(se)) {
                return true;
            }
        }
    }
    return false;
}

// Ensures `fold_storage` on a `StoreAtComputeAt` Func covers the exact transitive box required
// per iteration of `(compute_at_func, compute_at_var)` across any inlined or nested consumers.
void repair_fold_storage_factor(const DirectiveCheckContext &ctx, ScheduleTree &tree, int func_idx) {
    FuncScheduleSpec &sa = tree.funcs[func_idx];
    if (sa.placement != PlacementKind::StoreAtComputeAt || !sa.fold_storage.has_value()) {
        return;
    }
    const FuncNode &node = ctx.dag.nodes[func_idx];
    int fold_dim = -1;
    for (int d = 0; d < static_cast<int>(node.root_bounds.size()); ++d) {
        if (node.root_bounds[d].var == sa.fold_storage->dim_var) {
            fold_dim = d;
            break;
        }
    }
    const FuncNode *hnode = ctx.dag.find_node(sa.compute_at_func);
    if (fold_dim < 0 || hnode == nullptr || hnode->topo_index <= func_idx) {
        sa.fold_storage.reset();
        return;
    }
    const FuncScheduleSpec &hspec = tree.funcs[hnode->topo_index];
    if (hspec.stages.empty()) {
        sa.fold_storage.reset();
        return;
    }
    const auto inner_fp =
        compute_loop_footprint(*hnode, ctx.trace, hspec.stages[0], sa.compute_at_var);
    if (!inner_fp.has_value()) {
        sa.fold_storage.reset();
        return;
    }

    // Halide's `StorageFolding` requires affine monotonic accesses along `fold_dim` (non-affine
    // clamped/strided/gather accesses prevent sliding reuse and widen the required ring region).
    for (int k = func_idx; k < hnode->topo_index; ++k) {
        const FuncNode &kn = ctx.dag.nodes[k];
        for (const std::string &cname : kn.consumers) {
            const FuncNode *cn = ctx.dag.find_node(cname);
            if (!cn || cn->topo_index > hnode->topo_index) {
                continue;
            }
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name != kn.name) {
                    continue;
                }
                if (ef.is_downsample ||
                    (static_cast<size_t>(fold_dim) < ef.relation.dims.size() &&
                     ef.relation.dims[fold_dim].kind != CoordKind::Affine)) {
                    sa.fold_storage.reset();
                    return;
                }
            }
        }
    }

    // Reverse-topological box propagation from `hnode` down to `func_idx`.
    std::vector<std::vector<int64_t>> box_of(ctx.dag.nodes.size());
    box_of[hnode->topo_index] = inner_fp->pure_box;
    for (int k = hnode->topo_index - 1; k >= func_idx; --k) {
        const FuncNode &kn = ctx.dag.nodes[k];
        std::vector<int64_t> req;
        for (const std::string &cname : kn.consumers) {
            const FuncNode *cn = ctx.dag.find_node(cname);
            if (!cn || cn->topo_index <= k || box_of[cn->topo_index].empty()) {
                continue;
            }
            const std::vector<int64_t> c_req =
                compute_exact_producer_box_extents(ctx.dag, kn, *cn, box_of[cn->topo_index]);
            if (req.empty()) {
                req = c_req;
            } else {
                for (size_t d = 0; d < req.size() && d < c_req.size(); ++d) {
                    req[d] = (std::max)(req[d], c_req[d]);
                }
            }
        }
        if (!req.empty()) {
            box_of[k] = std::move(req);
        }
    }
    if (box_of[func_idx].size() <= static_cast<size_t>(fold_dim)) {
        sa.fold_storage.reset();
        return;
    }
    // Halide's `FoldStorage` requires `factor >= req_extent` (and `>= req_extent + 1` for async rings).
    const int64_t min_factor =
        box_of[func_idx][fold_dim] + (sa.async_producer ? int64_t{1} : int64_t{0});
    if (sa.fold_storage->factor < min_factor) {
        int new_f = (std::max)(2, sa.fold_storage->factor);
        while (new_f < min_factor && new_f < 64) {
            new_f *= 2;
        }
        if (new_f >= min_factor &&
            node.root_bounds[fold_dim].extent_est > static_cast<int64_t>(new_f) * 2) {
            sa.fold_storage->factor = new_f;
        } else {
            sa.fold_storage.reset();
        }
    }
}

// Returns true if `.async()` on Func `func_idx` meets Halide's `AsyncProducers` requirements: a
// CPU-threaded target, a forward-folded (factor >= 2) `StoreAtComputeAt` ring without hoisting or
// parallel loops, a single-stage single-valued Func, and no realized upstream producer nested
// between `store_at` and `compute_at` (`bad_producer_nesting_error`).
bool is_async_producer_legal(const DirectiveCheckContext &ctx, const ScheduleTree &tree, int func_idx) {
    const FuncScheduleSpec &sa = tree.funcs[func_idx];
    const FuncNode &node = ctx.dag.nodes[func_idx];
    if (ctx.caps.is_gpu || !ctx.caps.supports_cpu_threads || sa.hoist_storage ||
        sa.placement != PlacementKind::StoreAtComputeAt ||
        !sa.fold_storage.has_value() || sa.fold_storage->factor < 2 || !sa.fold_storage->fold_forward ||
        is_extern_func(node) || node.num_tuple_elements != 1 || num_func_stages(node) != 1) {
        return false;
    }
    for (const StageScheduleSpec &st : sa.stages) {
        for (const LoopBinding &lb : st.bindings) {
            if (lb.annotation == LoopAnnotation::Parallel) {
                return false;
            }
        }
    }
    std::vector<int> p_stack = {func_idx};
    std::set<int> seen_up;
    while (!p_stack.empty()) {
        const int cur = p_stack.back();
        p_stack.pop_back();
        for (const std::string &up_name : ctx.dag.nodes[cur].producers) {
            const FuncNode *up_n = ctx.dag.find_node(up_name);
            if (!up_n || !seen_up.insert(up_n->topo_index).second) {
                continue;
            }
            const FuncScheduleSpec &up_sp = tree.funcs[up_n->topo_index];
            if (up_sp.placement == PlacementKind::ComputeInline) {
                p_stack.push_back(up_n->topo_index);
            } else if (up_sp.placement != PlacementKind::ComputeRoot &&
                       !(up_sp.async_producer &&
                         up_sp.placement == PlacementKind::StoreAtComputeAt &&
                         up_sp.store_at_func == sa.store_at_func &&
                         up_sp.store_at_var == sa.store_at_var)) {
                return false;
            }
        }
    }
    return true;
}

// Keeps only the prefetches of Func `func_idx` that target a realized `ComputeRoot` Func with a
// positive offset and whose `at`/`from` loops both exist. Prefetches are dropped entirely on GPU
// and off `ComputeRoot`: inside a `ComputeAt` stage without its own outer row loop they widen the
// enclosing symbolic bounds into a multi-thousand-row inner prefetch loop.
void prune_illegal_prefetches(const DirectiveCheckContext &ctx, ScheduleTree &tree, int func_idx) {
    FuncScheduleSpec &sa = tree.funcs[func_idx];
    for (StageScheduleSpec &st : sa.stages) {
        if (st.prefetches.empty()) {
            continue;
        }
        if (ctx.caps.is_gpu || sa.placement != PlacementKind::ComputeRoot) {
            st.prefetches.clear();
            continue;
        }
        SimulatedStage sim = simulate_stage_loops(ctx.dag.nodes[func_idx], ctx.trace, st);
        std::vector<PrefetchSpec> kept_pf;
        for (const PrefetchSpec &pf : st.prefetches) {
            const FuncNode *tn = ctx.dag.find_node(pf.target_func);
            if (!tn || is_extern_func(*tn) || pf.offset < 1 ||
                tree.funcs[tn->topo_index].placement != PlacementKind::ComputeRoot) {
                continue;
            }
            bool has_at = false;
            bool has_from = false;
            for (const SimulatedLoop &sl : sim.inner_to_outer) {
                if (sl.var == pf.at_var) {
                    has_at = true;
                }
                if (sl.var == pf.from_var) {
                    has_from = true;
                }
            }
            if (has_at && has_from) {
                kept_pf.push_back(pf);
            }
        }
        st.prefetches = std::move(kept_pf);
    }
}

// Drops `.specialize()` and parameter guards on Func `func_idx` when it uses `compute_with`, when
// any Func in `tree` is `.async()`, or on DAGs with more than 3 subgraphs.
void suppress_unsafe_specializations(const DirectiveCheckContext &ctx, ScheduleTree &tree, int func_idx) {
    FuncScheduleSpec &sa = tree.funcs[func_idx];
    if (sa.specializations.empty() && sa.param_guards.empty()) {
        return;
    }
    const bool any_async = std::any_of(tree.funcs.begin(), tree.funcs.end(),
                                       [](const FuncScheduleSpec &f) { return f.async_producer; });
    if (!sa.compute_with_func.empty() || ctx.dag.subgraphs.size() > 3 || any_async) {
        sa.specializations.clear();
        sa.param_guards.clear();
    }
}

// Returns true if loop `at_var` of realized Func `anc_name` can host a virtual node: on CPU it must
// sit outside every vectorized loop; on GPU it must sit inside a `GPUBlock` loop and (unless
// `allow_gpu_thread`) outside every `GPUThread`/`GPULane` loop.
bool is_valid_anchor_scope(const DirectiveCheckContext &ctx,
                           const ScheduleTree &tree,
                           const std::string &anc_name,
                           const std::string &at_var,
                           bool allow_gpu_thread) {
    const FuncNode *anc_n = ctx.dag.find_node(anc_name);
    if (!anc_n || is_extern_func(*anc_n) ||
        tree.funcs[anc_n->topo_index].placement == PlacementKind::ComputeInline) {
        return false;
    }
    const bool is_gpu = ctx.caps.is_gpu;
    for (const auto &spath : ctx.stage_scopes[anc_n->topo_index]) {
        bool seen_outer = !is_gpu;
        bool seen_inner_vec_or_thread = false;
        for (size_t k = 0; k < spath.size(); ++k) {
            const ScopeEntry &se = spath[k];
            if (is_gpu && se.annotation == LoopAnnotation::GPUBlock) {
                seen_outer = true;
            }
            if ((!allow_gpu_thread && is_gpu &&
                 (se.annotation == LoopAnnotation::GPUThread ||
                  se.annotation == LoopAnnotation::GPULane)) ||
                (!is_gpu && se.annotation == LoopAnnotation::Vectorize)) {
                seen_inner_vec_or_thread = true;
            }
            if (se.func_name == anc_n->name && se.var_name == at_var &&
                seen_outer && !seen_inner_vec_or_thread) {
                // Halide forbids scheduling a Func in between GPU block loops.
                bool has_inner_gpu_block = false;
                if (is_gpu) {
                    for (size_t j = k + 1; j < spath.size(); ++j) {
                        if (spath[j].annotation == LoopAnnotation::GPUBlock) {
                            has_inner_gpu_block = true;
                            break;
                        }
                    }
                }
                if (!has_inner_gpu_block) {
                    return true;
                }
            }
        }
    }
    return false;
}

// Returns true when every stage of `anchor_node` that reads `producer_name` (or all stages if
// `producer_name` is read transitively via an inlined wrapper) contains `(eff_anchor, var_name)`
// in its simulated scope path. Prevents anchoring a `WrapEdge`/`SplitCone` on a stage-0 loop when
// the producer is only read in an update stage whose loop nest differs.
bool anchor_reading_stages_contain(const DirectiveCheckContext &ctx,
                                   const FuncNode &anchor_node,
                                   const std::string &producer_name,
                                   const std::string &eff_anchor,
                                   const std::string &var_name) {
    if (var_name.empty()) {
        return true;
    }
    const auto &scopes = ctx.stage_scopes[static_cast<size_t>(anchor_node.topo_index)];
    if (scopes.empty()) {
        return false;
    }
    std::set<int> read_stages;
    for (const EdgeFootprint &ef : anchor_node.incoming_edges) {
        if (ef.producer_name == producer_name && ef.consumer_stage >= 0 &&
            static_cast<size_t>(ef.consumer_stage) < scopes.size()) {
            read_stages.insert(ef.consumer_stage);
        }
    }
    auto path_has_var = [&](const std::vector<ScopeEntry> &path) {
        return std::any_of(path.begin(), path.end(), [&](const ScopeEntry &se) {
            return se.func_name == eff_anchor && se.var_name == var_name;
        });
    };
    if (!read_stages.empty()) {
        return std::all_of(read_stages.begin(), read_stages.end(), [&](int st) {
            return path_has_var(scopes[static_cast<size_t>(st)]);
        });
    }
    return std::all_of(scopes.begin(), scopes.end(), path_has_var);
}

// Returns true if every consumer of `WrapEdge` `vn` on Func `func_idx` is a realized, non-extern
// Func other than `func_idx` that (when the wrapper is anchored on an outer Func) is nested inside
// `(eff_anchor, vn.compute_at_var)`. Sets `*single_cons` to the last consumer checked.
bool consumers_nested_in_anchor(const DirectiveCheckContext &ctx,
                                const ScheduleTree &tree,
                                int func_idx,
                                const StagingSpec &vn,
                                const std::string &eff_anchor,
                                const FuncNode **single_cons) {
    const std::string &prod_name = ctx.dag.nodes[static_cast<size_t>(func_idx)].name;
    auto check_consumer = [&](const FuncNode *cn_node) -> bool {
        if (!cn_node || cn_node->topo_index == func_idx || is_extern_func(*cn_node) ||
            tree.funcs[cn_node->topo_index].placement == PlacementKind::ComputeInline) {
            return false;
        }
        if (eff_anchor == cn_node->name) {
            if (!anchor_reading_stages_contain(ctx, *cn_node, prod_name, eff_anchor, vn.compute_at_var) ||
                !anchor_reading_stages_contain(ctx, *cn_node, prod_name, eff_anchor, vn.store_at_var)) {
                return false;
            }
        } else if (!scope_paths_contain(ctx.stage_scopes[cn_node->topo_index], [&](const ScopeEntry &se) {
                       return se.func_name == eff_anchor && se.var_name == vn.compute_at_var;
                   })) {
            return false;
        }
        *single_cons = cn_node;
        return true;
    };
    if (!vn.consumer_funcs.empty()) {
        for (const std::string &cn : vn.consumer_funcs) {
            if (!check_consumer(ctx.dag.find_node(cn))) {
                return false;
            }
        }
        return true;
    }
    const auto read_sites = collect_effective_read_sites(ctx.dag, tree, func_idx);
    for (const auto &[c_idx, _] : read_sites) {
        if (c_idx < 0 || static_cast<size_t>(c_idx) >= ctx.dag.nodes.size() ||
            !check_consumer(&ctx.dag.nodes[static_cast<size_t>(c_idx)])) {
            return false;
        }
    }
    return true;
}

// Returns true if register-staging `WrapEdge` `vn` has a valid `reg_compute_at_var` loop: in its
// single consumer's (or the anchor's) scope, or at a valid anchor scope when it has no consumers.
bool has_register_staging_scope(const DirectiveCheckContext &ctx,
                                const ScheduleTree &tree,
                                const StagingSpec &vn,
                                const std::string &eff_anchor,
                                const FuncNode *single_cons) {
    if (single_cons && vn.consumer_funcs.size() == 1) {
        return scope_paths_contain(ctx.stage_scopes[single_cons->topo_index], [&](const ScopeEntry &se) {
            return (se.func_name == single_cons->name || se.func_name == eff_anchor) &&
                   se.var_name == vn.reg_compute_at_var;
        });
    }
    if (vn.consumer_funcs.empty()) {
        return is_valid_anchor_scope(ctx, tree, eff_anchor, vn.reg_compute_at_var, true);
    }
    return false;
}

// Downgrades a vectorized `GPUSharedAsync` `WrapEdge` `vn` on Func `func_idx` to synchronous
// `GPUShared` when the region required at its anchor loop is not a whole multiple of the
// `max(2, bx) * vec_lanes` copy width along dimension 0.
void downgrade_misaligned_async_copy(const DirectiveCheckContext &ctx,
                                     const ScheduleTree &tree,
                                     int func_idx,
                                     const std::string &eff_anchor,
                                     StagingSpec &vn) {
    if (vn.memory_type != MemoryType::GPUSharedAsync) {
        return;
    }
    const FuncNode &node = ctx.dag.nodes[func_idx];
    const PlacementKind pl = tree.funcs[func_idx].placement;
    const bool valid_global_source =
        (pl == PlacementKind::ComputeRoot) ||
        (node.is_wrapper && node.producers.empty() && node.stages.size() == 1 &&
         node.stages[0].algebra.branch_folding.is_identity_image_wrapper);
    if (!valid_global_source || node.num_tuple_elements != 1 ||
        node.has_boundary_clamp_select || is_extern_func(node)) {
        vn.memory_type = MemoryType::GPUShared;
        return;
    }
    if (vn.vec_lanes < 2) {
        return;
    }
    const FuncNode *anc_n = ctx.dag.find_node(eff_anchor);
    int64_t req_ext0 = 0;
    if (anc_n && anc_n->topo_index >= 0 &&
        anc_n->topo_index < static_cast<int>(tree.funcs.size())) {
        const std::vector<int64_t> required = required_producer_box_at(
            ctx.dag, ctx.trace, ctx.dag.nodes[func_idx], *anc_n, tree.funcs[anc_n->topo_index], vn.compute_at_var);
        if (!required.empty()) {
            req_ext0 = required[0];
        }
    }
    const int64_t need0 = static_cast<int64_t>((std::max)(2, vn.bx)) *
                          static_cast<int64_t>(vn.vec_lanes);
    if (req_ext0 > 0 && (req_ext0 < need0 || (req_ext0 % need0) != 0)) {
        vn.memory_type = MemoryType::GPUShared;
    }
}

// Returns true if `WrapEdge` `vn` on Func `func_idx` can `compute_with` its peer: on GPU, an
// earlier Func of the same rank with a matching non-register, non-chained `WrapEdge` (same single
// consumer, anchor loop, block shape, and vectorization).
bool validate_compute_with_peer(const DirectiveCheckContext &ctx,
                                const ScheduleTree &tree,
                                int func_idx,
                                const std::string &eff_anchor,
                                const StagingSpec &vn) {
    const FuncNode &node = ctx.dag.nodes[func_idx];
    const FuncNode *peer_n = ctx.dag.find_node(vn.compute_with_peer_func);
    if (!peer_n || peer_n->topo_index < 0 || peer_n->topo_index >= func_idx ||
        !ctx.caps.is_gpu ||
        node.root_bounds.size() < 2 ||
        peer_n->root_bounds.size() != node.root_bounds.size() ||
        vn.stage_loads_in_registers ||
        vn.consumer_funcs.size() != 1) {
        return false;
    }
    for (const StagingSpec &psi : tree.funcs[peer_n->topo_index].stagings) {
        if (psi.kind == StagingKind::WrapEdge &&
            !psi.stage_loads_in_registers &&
            psi.compute_with_peer_func.empty() &&
            psi.consumer_funcs == vn.consumer_funcs &&
            psi.effective_anchor_func() == eff_anchor &&
            psi.compute_at_var == vn.compute_at_var &&
            psi.bx == vn.bx &&
            psi.by == vn.by &&
            ((psi.vec_lanes >= 2) == (vn.vec_lanes >= 2))) {
            return true;
        }
    }
    return false;
}

// Returns true if the producer `func_idx` is scheduled at or outside the `WrapEdge` wrapper's
// `(eff_anchor, vn.compute_at_var)` loop so the wrapper's reads of `func_idx` are in scope.
bool producer_encloses_wrapper(const DirectiveCheckContext &ctx,
                               const ScheduleTree &tree,
                               int func_idx,
                               const StagingSpec &vn,
                               const std::string &eff_anchor) {
    const FuncScheduleSpec &ps = tree.funcs[func_idx];
    if (ps.placement == PlacementKind::ComputeRoot || ps.placement == PlacementKind::ComputeInline) {
        return true;
    }
    const FuncNode *anc_n = ctx.dag.find_node(eff_anchor);
    if (!anc_n) {
        return false;
    }
    for (const auto &spath : ctx.stage_scopes[anc_n->topo_index]) {
        bool saw_prod_site = false;
        for (const ScopeEntry &se : spath) {
            if (se.func_name == ps.compute_at_func && se.var_name == ps.compute_at_var) {
                saw_prod_site = true;
            }
            if (se.func_name == eff_anchor && se.var_name == vn.compute_at_var) {
                if (saw_prod_site) {
                    return true;
                }
                break;
            }
        }
    }
    return false;
}

// Validates `WrapEdge` `vn` on Func `func_idx` anchored at `eff_anchor`. Returns false if it must be
// dropped; otherwise repairs register staging, async copy, and `compute_with` peer fields in place.
bool sanitize_wrap_edge(const DirectiveCheckContext &ctx,
                        const ScheduleTree &tree,
                        int func_idx,
                        const std::string &eff_anchor,
                        StagingSpec &vn) {
    if (is_extern_func(ctx.dag.nodes[func_idx])) {
        return false;
    }
    if (!producer_encloses_wrapper(ctx, tree, func_idx, vn, eff_anchor)) {
        return false;
    }
    // Drop redundant CPU Stack/Auto `.in()` copies when the producer is already `ComputeAt`
    // at the exact same `(eff_anchor, vn.compute_at_var)` loop.
    const FuncScheduleSpec &ps = tree.funcs[func_idx];
    if (!ctx.caps.is_gpu &&
        ps.placement == PlacementKind::ComputeAt &&
        ps.compute_at_func == eff_anchor &&
        ps.compute_at_var == vn.compute_at_var &&
        vn.memory_type != MemoryType::Register) {
        return false;
    }
    const FuncNode *single_cons = nullptr;
    if (!consumers_nested_in_anchor(ctx, tree, func_idx, vn, eff_anchor, &single_cons)) {
        return false;
    }
    if (vn.stage_loads_in_registers &&
        !has_register_staging_scope(ctx, tree, vn, eff_anchor, single_cons)) {
        vn.stage_loads_in_registers = false;
        vn.reg_compute_at_var.clear();
    }
    downgrade_misaligned_async_copy(ctx, tree, func_idx, eff_anchor, vn);
    if (!vn.compute_with_peer_func.empty() &&
        !validate_compute_with_peer(ctx, tree, func_idx, eff_anchor, vn)) {
        vn.compute_with_peer_func.clear();
    }
    return true;
}

// Returns false if virtual node `vn` of Func `func_idx` must be dropped: a `SelfWrapRoot` off a
// non-output `ComputeRoot` Func, an anchor (or store) loop that cannot host it, or an invalid
// `WrapEdge`. Repairs `vn` in place otherwise.
bool sanitize_virtual_node(const DirectiveCheckContext &ctx,
                           const ScheduleTree &tree,
                           int func_idx,
                           StagingSpec &vn) {
    if (vn.kind == StagingKind::SelfWrapRoot) {
        if (vn.memory_type == MemoryType::Tile && !vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
            return !ctx.dag.nodes[func_idx].is_output &&
                   is_valid_anchor_scope(ctx, tree, vn.anchor_func, vn.compute_at_var, false);
        }
        return tree.funcs[func_idx].placement == PlacementKind::ComputeRoot &&
               !ctx.dag.nodes[func_idx].is_output;
    }
    const std::string eff_anchor = vn.effective_anchor_func();
    const bool allow_thread_anchor =
        (vn.kind == StagingKind::WrapEdge && vn.memory_type == MemoryType::Register &&
         vn.stage_loads_in_registers);
    if (!is_valid_anchor_scope(ctx, tree, eff_anchor, vn.compute_at_var, allow_thread_anchor) ||
        (!vn.store_at_var.empty() &&
         !is_valid_anchor_scope(ctx, tree, eff_anchor, vn.store_at_var, allow_thread_anchor))) {
        return false;
    }
    if (vn.kind == StagingKind::WrapEdge) {
        return sanitize_wrap_edge(ctx, tree, func_idx, eff_anchor, vn);
    }
    if (vn.kind == StagingKind::SplitCone) {
        const std::string &prod_name = ctx.dag.nodes[static_cast<size_t>(func_idx)].name;
        auto consumer_in_anchor = [&](const FuncNode *cn_node) -> bool {
            if (!cn_node || cn_node->topo_index == func_idx || is_extern_func(*cn_node)) {
                return false;
            }
            if (tree.funcs[cn_node->topo_index].placement == PlacementKind::ComputeInline) {
                const auto sites = collect_effective_read_sites(ctx.dag, tree, cn_node->topo_index);
                if (sites.empty()) {
                    return false;
                }
                for (const auto &[c_idx, _] : sites) {
                    if (c_idx < 0 || static_cast<size_t>(c_idx) >= ctx.dag.nodes.size()) {
                        return false;
                    }
                    const FuncNode &rn = ctx.dag.nodes[static_cast<size_t>(c_idx)];
                    if (rn.name == eff_anchor) {
                        if (!anchor_reading_stages_contain(ctx, rn, cn_node->name, eff_anchor, vn.compute_at_var) ||
                            !anchor_reading_stages_contain(ctx, rn, cn_node->name, eff_anchor, vn.store_at_var)) {
                            return false;
                        }
                    } else if (!scope_paths_contain(ctx.stage_scopes[c_idx], [&](const ScopeEntry &se) {
                                   return se.func_name == eff_anchor && se.var_name == vn.compute_at_var;
                               })) {
                        return false;
                    }
                }
                return true;
            }
            if (eff_anchor == cn_node->name) {
                return anchor_reading_stages_contain(ctx, *cn_node, prod_name, eff_anchor, vn.compute_at_var) &&
                       anchor_reading_stages_contain(ctx, *cn_node, prod_name, eff_anchor, vn.store_at_var);
            }
            return scope_paths_contain(ctx.stage_scopes[cn_node->topo_index], [&](const ScopeEntry &se) {
                return se.func_name == eff_anchor && se.var_name == vn.compute_at_var;
            });
        };
        if (vn.consumer_funcs.empty()) {
            return false;
        }
        for (const std::string &cn : vn.consumer_funcs) {
            if (!consumer_in_anchor(ctx.dag.find_node(cn))) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace

void try_apply_sibling_compute_with(ScheduleTree &tree,
                                    const FuncGraphInfo &dag,
                                    const TraceReport *trace,
                                    const Subgraph &sg) {
    std::set<std::string> has_child_computed_at;
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (!is_nested_placement(fs)) {
            continue;
        }
        has_child_computed_at.insert(fs.compute_at_func);
        if (!fs.store_at_func.empty()) {
            has_child_computed_at.insert(fs.store_at_func);
        }
    }

    std::set<int> already_paired;
    for (size_t i = 0; i < sg.func_indices.size(); ++i) {
        const int idx_a = sg.func_indices[i];
        if (already_paired.count(idx_a) > 0) {
            continue;
        }
        const FuncNode &na = dag.nodes[idx_a];
        const FuncScheduleSpec &sa = tree.funcs[idx_a];
        if (!is_eligible_for_compute_with(na, sa, has_child_computed_at)) {
            continue;
        }

        for (size_t j = i + 1; j < sg.func_indices.size(); ++j) {
            const int idx_b = sg.func_indices[j];
            if (already_paired.count(idx_b) > 0) {
                continue;
            }
            const FuncNode &nb = dag.nodes[idx_b];
            const FuncScheduleSpec &sb = tree.funcs[idx_b];
            if (!is_eligible_for_compute_with(nb, sb, has_child_computed_at)) {
                continue;
            }
            if (!share_compute_site(sa, sb)) {
                continue;
            }
            if (has_transitive_path(dag, idx_a, idx_b) || has_transitive_path(dag, idx_b, idx_a)) {
                continue;
            }
            if (!shares_common_producer(na, nb)) {
                continue;
            }
            // Identical effective read sites ensure a fused group is never partially skipped; when
            // siblings already share the exact same `(compute_at_func, compute_at_var)` enclosure
            // and matching domain extents (e.g. `Ix`/`Iy` feeding `Sxx`/`Syy`/`Sxy`), they can also
            // fuse cleanly as long as both remain live at that shared anchor.
            if (is_nested_placement(sa)) {
                auto sites_a = collect_effective_read_sites(dag, tree, idx_a);
                auto sites_b = collect_effective_read_sites(dag, tree, idx_b);
                if (sites_a.empty() || sites_b.empty()) {
                    continue;
                }
                if (sites_a != sites_b &&
                    (sa.placement != PlacementKind::ComputeAt ||
                     na.root_bounds.size() != nb.root_bounds.size())) {
                    continue;
                }
            }
            if (!have_matching_split_specs(sa.stages[0], sb.stages[0])) {
                continue;
            }

            SimulatedStage sim_a = simulate_stage_loops(na, trace, sa.stages[0]);
            SimulatedStage sim_b = simulate_stage_loops(nb, trace, sb.stages[0]);
            if (!have_identical_simulated_loops(sim_a, sim_b)) {
                continue;
            }
            if (sa.placement == PlacementKind::ComputeAt) {
                bool extents_match = true;
                for (size_t k = 1; k < sim_a.inner_to_outer.size(); ++k) {
                    if (sim_a.inner_to_outer[k].total_extent_est != sim_b.inner_to_outer[k].total_extent_est) {
                        extents_match = false;
                        break;
                    }
                }
                if (!extents_match) {
                    continue;
                }
            }

            // Fuse down to the loop immediately outside the innermost vectorized loop.
            tree.funcs[idx_a].compute_with_func = nb.name;
            tree.funcs[idx_a].compute_with_var = sim_a.inner_to_outer[1].var;
            tree.funcs[idx_a].compute_with_align = LoopAlignStrategy::Auto;
            already_paired.insert(idx_a);
            already_paired.insert(idx_b);
            break;
        }
    }
}

FuncScheduleSpec build_safe_root_func_spec(const FuncNode &node,
                                           const TraceReport *trace,
                                           const Target &target,
                                           const HardwareProfile &hw,
                                           const GrammarConfig &gtune) {
    FuncScheduleSpec spec;
    spec.func_index = node.topo_index;
    spec.func_name = node.name;
    spec.placement = PlacementKind::ComputeRoot;
    spec.tile_x = 1;
    spec.tile_y = 1;
    spec.unroll_factor = 1;

    if (is_extern_func(node)) {
        return spec;
    }

    CPUCandidateConfig cpu_base;
    cpu_base.lattice_level = FusionDepth::AllRoot;
    cpu_base.allow_inline = false;
    cpu_base.tile_y = 32;
    cpu_base.fuse_outer_parallel = true;
    cpu_base.rdom_strategy = RDomStrategy::RegisterAccum;

    GPUCandidateConfig gpu_base;
    gpu_base.bx = 16;
    gpu_base.by = 16;
    gpu_base.coarsen_x = 1;
    gpu_base.coarsen_y = 1;
    gpu_base.lattice_level = FusionDepth::AllRoot;
    gpu_base.allow_inline = false;
    gpu_base.rdom_strategy = RDomStrategy::RegisterAccum;

    apply_stage_schedules(spec, node, trace, target, hw, cpu_base, gpu_base, gtune);
    return spec;
}

namespace {

// Strips disallowed stage-level loop transforms, bindings, prefetches, atomic/rfactor flags,
// and target directives from `st`, recording any deleted split/fused loop names in `removed`.
void strip_disallowed_stage_directives(StageScheduleSpec &st,
                                       uint64_t mask,
                                       std::set<std::string> &removed) {
    const auto allow = [mask](ScheduleDirective d) {
        return (mask & directive_bit(d)) != 0;
    };

    if (!allow(ScheduleDirective::Split)) {
        for (const SplitDirective &sp : st.splits) {
            removed.insert(sp.outer_var);
            removed.insert(sp.inner_var);
        }
        st.splits.clear();
    }

    if (!allow(ScheduleDirective::Fuse)) {
        for (const FuseDirective &fu : st.fuses) {
            removed.insert(fu.fused_var);
        }
        st.fuses.clear();
    } else if (!removed.empty()) {
        std::vector<FuseDirective> kept_fuses;
        for (const FuseDirective &fu : st.fuses) {
            if (removed.count(fu.var1) > 0 || removed.count(fu.var2) > 0) {
                removed.insert(fu.fused_var);
            } else {
                kept_fuses.push_back(fu);
            }
        }
        st.fuses = std::move(kept_fuses);
    }

    if (!allow(ScheduleDirective::Reorder)) {
        st.reorder_vars.clear();
    } else if (!removed.empty()) {
        st.reorder_vars.erase(
            std::remove_if(st.reorder_vars.begin(), st.reorder_vars.end(),
                           [&](const std::string &v) { return removed.count(v) > 0; }),
            st.reorder_vars.end());
    }

    std::vector<LoopBinding> kept_bindings;
    for (const LoopBinding &b : st.bindings) {
        if (removed.count(b.var) > 0) {
            continue;
        }
        const std::optional<ScheduleDirective> dir = directive_for(b.annotation);
        if (dir.has_value() && !allow(*dir)) {
            continue;
        }
        kept_bindings.push_back(b);
    }
    st.bindings = std::move(kept_bindings);

    if (!allow(ScheduleDirective::Prefetch)) {
        st.prefetches.clear();
    } else if (!removed.empty()) {
        st.prefetches.erase(
            std::remove_if(st.prefetches.begin(), st.prefetches.end(),
                           [&](const PrefetchSpec &pf) {
                               return removed.count(pf.at_var) > 0 || removed.count(pf.from_var) > 0;
                           }),
            st.prefetches.end());
    }

    if (!allow(ScheduleDirective::Atomic)) {
        st.use_atomic = false;
    }
    if (!allow(ScheduleDirective::AllowRaceConditions)) {
        st.allow_race_conditions = false;
    }
    if (!allow(ScheduleDirective::RFactor)) {
        st.rfactor = RFactorSpec{};
    }

    std::vector<TargetDirective> kept_td;
    const TargetDirectiveRegistry &dir_reg = TargetDirectiveRegistry::instance();
    for (const TargetDirective &td : st.target_directives) {
        if (!dir_reg.is_allowed(td, mask)) {
            continue;
        }
        if (!td.var_name.empty() && removed.count(td.var_name) > 0) {
            continue;
        }
        kept_td.push_back(td);
    }
    st.target_directives = std::move(kept_td);
}

// Filters and sanitizes `.in()` / `.clone_in()` / `rfactor` staging specs on `sa` against `mask`
// and any loop variables deleted in Pass 1.
void strip_disallowed_staging_directives(
    FuncScheduleSpec &sa,
    uint64_t mask,
    const std::map<std::string, std::set<std::string>> &removed_vars) {
    if (sa.stagings.empty()) {
        return;
    }
    const auto allow = [mask](ScheduleDirective d) {
        return (mask & directive_bit(d)) != 0;
    };
    const auto var_removed = [&](const std::string &fn, const std::string &var) {
        if (fn.empty() || var.empty()) {
            return false;
        }
        auto it = removed_vars.find(fn);
        return it != removed_vars.end() && it->second.count(var) > 0;
    };

    std::vector<StagingSpec> kept_vn;
    for (StagingSpec vn : sa.stagings) {
        if (!allow(directive_for(vn.kind))) {
            continue;
        }
        const std::string eff_anc = vn.effective_anchor_func();
        if (vn.kind != StagingKind::SelfWrapRoot &&
            (!allow(ScheduleDirective::ComputeAt) || var_removed(eff_anc, vn.compute_at_var))) {
            continue;
        }
        if (vn.kind == StagingKind::SelfWrapRoot && !allow(ScheduleDirective::ComputeAt) &&
            !vn.compute_at_var.empty()) {
            continue;
        }
        if (!vn.store_at_var.empty() &&
            ((vn.store_at_var == "__root" && !allow(ScheduleDirective::StoreRoot)) ||
             (vn.store_at_var != "__root" && !allow(ScheduleDirective::StoreAt)) ||
             var_removed(eff_anc, vn.store_at_var))) {
            vn.store_at_var.clear();
        }
        if (!allow(ScheduleDirective::StoreIn)) {
            vn.memory_type = MemoryType::Auto;
        }
        if (!allow(ScheduleDirective::HoistStorage)) {
            vn.hoist_storage = false;
        }
        if (!allow(ScheduleDirective::AlignStorage)) {
            vn.align_modulus = 0;
        }
        if (!allow(ScheduleDirective::ComputeWith)) {
            vn.compute_with_peer_func.clear();
        }
        if (!allow(ScheduleDirective::Vectorize)) {
            vn.vec_lanes = 1;
            vn.reg_vec_lanes = 1;
        }
        if (!allow(ScheduleDirective::Split)) {
            vn.vec_lanes = 1;
            vn.reg_vec_lanes = 1;
            vn.bx = 0;
            vn.by = 0;
            vn.unroll_outer = 1;
            vn.reg_unroll_x = 1;
            vn.reg_unroll_y = 1;
            vn.scatter_dim = -1;
            vn.scatter_x_tile = 1;
        }
        if (!allow(ScheduleDirective::GPUThreads)) {
            vn.bx = 0;
            vn.by = 0;
        }
        if (!allow(ScheduleDirective::Unroll)) {
            vn.unroll_outer = 1;
            vn.reg_unroll_x = 1;
            vn.reg_unroll_y = 1;
        }
        if (!allow(ScheduleDirective::In)) {
            vn.stage_loads_in_registers = false;
        }
        if (!allow(ScheduleDirective::BoundExtent)) {
            vn.bound_extents.clear();
        }
        kept_vn.push_back(std::move(vn));
    }
    sa.stagings = std::move(kept_vn);
}

// Strips disallowed Func-level storage, misc, staging, and placement directives from `sa`.
void strip_disallowed_func_directives(
    ScheduleTree &tree,
    const FuncNode &node,
    FuncScheduleSpec &sa,
    uint64_t mask,
    const std::map<std::string, std::set<std::string>> &removed_vars) {
    const auto allow = [mask](ScheduleDirective d) {
        return (mask & directive_bit(d)) != 0;
    };
    const auto var_removed = [&](const std::string &fn, const std::string &var) {
        if (fn.empty() || var.empty()) {
            return false;
        }
        auto it = removed_vars.find(fn);
        return it != removed_vars.end() && it->second.count(var) > 0;
    };

    if (!allow(ScheduleDirective::StoreIn)) {
        sa.memory_type = MemoryType::Auto;
    }
    if (!allow(ScheduleDirective::ReorderStorage)) {
        sa.storage_order.clear();
    }
    if (!allow(ScheduleDirective::AlignStorage)) {
        sa.align_dim_var.clear();
        sa.align_modulus = 0;
    }
    if (!allow(ScheduleDirective::BoundExtent)) {
        sa.bound_extents.clear();
    }
    if (!allow(ScheduleDirective::FoldStorage)) {
        sa.fold_storage.reset();
    }
    if (!allow(ScheduleDirective::HoistStorage)) {
        sa.hoist_storage = false;
    }
    const TargetDirectiveRegistry &dir_reg = TargetDirectiveRegistry::instance();
    sa.target_directives.erase(
        std::remove_if(sa.target_directives.begin(), sa.target_directives.end(),
                       [&](const TargetDirective &td) {
                           return !dir_reg.is_allowed(td, mask);
                       }),
        sa.target_directives.end());

    if (!allow(ScheduleDirective::Async)) {
        sa.async_producer = false;
    }
    if (!allow(ScheduleDirective::Specialize)) {
        sa.specializations.clear();
        sa.param_guards.clear();
    }
    if (!allow(ScheduleDirective::NeverPartitionAll)) {
        sa.never_partition_all = false;
    }
    if (!allow(ScheduleDirective::ComputeWith) ||
        var_removed(sa.compute_with_func, sa.compute_with_var)) {
        sa.compute_with_func.clear();
        sa.compute_with_var.clear();
        sa.compute_with_align = LoopAlignStrategy::Auto;
    }

    strip_disallowed_staging_directives(sa, mask, removed_vars);

    if (sa.placement == PlacementKind::StoreAtComputeAt) {
        const bool store_disallowed =
            (sa.store_at_var == "__root" && !allow(ScheduleDirective::StoreRoot)) ||
            (sa.store_at_var != "__root" && !allow(ScheduleDirective::StoreAt)) ||
            var_removed(sa.store_at_func, sa.store_at_var);
        if (store_disallowed) {
            sa.placement = PlacementKind::ComputeAt;
            sa.store_at_func.clear();
            sa.store_at_var.clear();
            sa.fold_storage.reset();
            sa.hoist_storage = false;
        }
    }
    if (sa.placement == PlacementKind::ComputeAt ||
        sa.placement == PlacementKind::StoreAtComputeAt) {
        if (!allow(ScheduleDirective::ComputeAt) ||
            var_removed(sa.compute_at_func, sa.compute_at_var)) {
            sa.placement = PlacementKind::ComputeRoot;
            sa.clear_anchors();
            sa.fold_storage.reset();
            sa.hoist_storage = false;
            if (sa.memory_type == MemoryType::GPUShared ||
                sa.memory_type == MemoryType::GPUSharedAsync ||
                sa.memory_type == MemoryType::Stack ||
                sa.memory_type == MemoryType::Register) {
                sa.memory_type = MemoryType::Auto;
            }
        }
    }
    if (sa.placement == PlacementKind::ComputeInline && !allow(ScheduleDirective::ComputeInline)) {
        sa.placement = PlacementKind::ComputeRoot;
    }
    if (sa.placement == PlacementKind::ComputeRoot && !allow(ScheduleDirective::ComputeRoot) &&
        !node.is_output && !is_extern_func(node) && can_inline_func(node) &&
        allow(ScheduleDirective::ComputeInline) && nothing_anchored_to(tree, node.name)) {
        sa.placement = PlacementKind::ComputeInline;
        sa.stages.clear();
        sa.storage_order.clear();
        sa.align_dim_var.clear();
        sa.align_modulus = 0;
        sa.bound_extents.clear();
        sa.fold_storage.reset();
        sa.hoist_storage = false;
        sa.memory_type = MemoryType::Auto;
    }
}

}  // namespace

// Enforces `gtune.allowed_directives` in two passes: first strips disallowed stage transforms
// (recording removed loop variables), then strips/demotes dependent Func and staging directives.
void enforce_allowed_directives(ScheduleTree &tree,
                                const FuncGraphInfo &dag,
                                const GrammarConfig &gtune) {
    if (is_all_directives_allowed(gtune)) {
        return;
    }
    const uint64_t mask = resolve_allowed_directives_mask(gtune.allowed_directives);
    const int n_funcs = static_cast<int>(dag.nodes.size());
    std::map<std::string, std::set<std::string>> removed_vars;

    for (int i = 0; i < n_funcs; ++i) {
        FuncScheduleSpec &sa = tree.funcs[i];
        std::set<std::string> &removed = removed_vars[sa.func_name];
        for (StageScheduleSpec &st : sa.stages) {
            strip_disallowed_stage_directives(st, mask, removed);
        }
    }
    for (int i = 0; i < n_funcs; ++i) {
        strip_disallowed_func_directives(tree, dag.nodes[i], tree.funcs[i], mask, removed_vars);
    }
}

void legalize_schedule(ScheduleTree &tree,
                       const FuncGraphInfo &dag,
                       const TraceReport *trace,
                       const Target &target,
                       const HardwareProfile &hw,
                       const TuningConfig &tuning) {
    const GrammarConfig &gtune = tuning.grammar;
    const int n_funcs = static_cast<int>(dag.nodes.size());
    tree.funcs.resize(n_funcs);
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);

    const bool allow_inline = is_directive_allowed(gtune, ScheduleDirective::ComputeInline);
    for (int i = 0; i < n_funcs; ++i) {
        if (!allow_inline && tree.funcs[i].placement == PlacementKind::ComputeInline) {
            tree.funcs[i].placement = PlacementKind::ComputeRoot;
        }
        normalize_func_placement_and_storage(
            i, dag.nodes[i], trace, target, hw, gtune, tree.funcs[i]);
    }

    std::vector<std::vector<std::vector<ScopeEntry>>> stage_scopes(n_funcs);
    for (int i = n_funcs - 1; i >= 0; --i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        if (is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
            continue;
        }

        std::vector<ScopeEntry> enclosing_prefix;
        if (!verify_lca_scope_and_sanitize_gpu_nesting(
                dag, tree, i, stage_scopes, target, spec, enclosing_prefix)) {
            if (node.prefer_inline && nothing_anchored_to(tree, node.name)) {
                spec.placement = PlacementKind::ComputeInline;
                normalize_func_placement_and_storage(i, node, trace, target, hw, gtune, spec);
                continue;
            }
            spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
            enclosing_prefix.clear();
        }

        if (spec.placement == PlacementKind::ComputeRoot && enclosing_prefix.empty()) {
            for (const StagingSpec &vn : spec.stagings) {
                if (vn.kind == StagingKind::SelfWrapRoot && vn.memory_type == MemoryType::Tile &&
                    !vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
                    if (const FuncNode *anc_n = dag.find_node(vn.anchor_func);
                        anc_n != nullptr && !stage_scopes[anc_n->topo_index].empty()) {
                        const auto &apath = stage_scopes[anc_n->topo_index][0];
                        for (size_t k = 0; k < apath.size(); ++k) {
                            if (apath[k].func_name == anc_n->name &&
                                apath[k].var_name == vn.compute_at_var) {
                                enclosing_prefix.assign(apath.begin(), apath.begin() + k + 1);
                                break;
                            }
                        }
                    }
                    break;
                }
            }
        }

        validate_or_rebuild_func_stages(
            node, trace, target, hw, hw_model, gtune, spec, enclosing_prefix, stage_scopes[i]);
    }

    // Per-Func post-pass over directives that depend on other Funcs' final placements and loops.
    const HardwareCapabilities target_caps = HardwareCapabilities::from_target(target);
    const DirectiveCheckContext ctx{dag, trace, target_caps, stage_scopes};
    // Repair transitive `fold_storage` factors and validate every Func's `async_producer` flag
    // before specialization checks scan `tree.funcs`.
    for (int i = 0; i < n_funcs; ++i) {
        repair_fold_storage_factor(ctx, tree, i);
        FuncScheduleSpec &sa = tree.funcs[i];
        if (sa.async_producer && !is_async_producer_legal(ctx, tree, i)) {
            sa.async_producer = false;
        }
    }
    for (int i = 0; i < n_funcs; ++i) {
        FuncScheduleSpec &sa = tree.funcs[i];
        prune_illegal_prefetches(ctx, tree, i);
        suppress_unsafe_specializations(ctx, tree, i);

        if (!sa.stagings.empty()) {
            std::vector<StagingSpec> kept_vn;
            for (StagingSpec vn : sa.stagings) {
                if (sanitize_virtual_node(ctx, tree, i, vn)) {
                    kept_vn.push_back(std::move(vn));
                }
            }
            sa.stagings = std::move(kept_vn);
        }

        if (!sa.compute_with_func.empty() && !is_valid_compute_with_pair(dag, tree, trace, i, sa)) {
            sa.compute_with_func.clear();
            sa.compute_with_var.clear();
            sa.compute_with_align = LoopAlignStrategy::Auto;
        }
    }

    sanitize_gpu_lane_extents(tree, dag, hw_model);
    sanitize_tile_memory_allocations(tree, dag, trace, target, hw, gtune);
    enforce_allowed_directives(tree, dag, gtune);
    drop_bounds_not_covering_compute_site(tree, dag, trace);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
