#include "Legality.h"

#include "RecomputeOrStore.h"
#include "Reduction.h"
#include "Tiling.h"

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

// Per-iteration extent of every root dimension of `node`'s stage `st` inside one iteration of loop
// `at_var`, from the stage's final split/fuse/reorder nest: a dimension with a loop at or outside
// `at_var` spans that loop's step; any other dimension spans its full estimated extent.
// Outputs: pure-dim box (in `node.root_bounds` order) and RVar slice extents, or nullopt if `at_var`
// is not a loop of `st`.
struct LoopFootprint {
    std::vector<int64_t> pure_box;
    std::map<std::string, int64_t> rvar_slices;
};

std::optional<LoopFootprint> footprint_inside_loop(const FuncNode &node,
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

    // (root dim, step) components of every loop var; fused vars carry both operands' components.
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
        comps[sp.outer_var] = {{root, step * (std::max)(1, sp.factor)}};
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
                fit->second = (std::min)(fit->second, step);
            }
        }
    }

    LoopFootprint fp;
    fp.pure_box.resize(node.root_bounds.size());
    for (size_t d = 0; d < node.root_bounds.size(); ++d) {
        const int64_t full = (std::max)(int64_t{1}, node.root_bounds[d].extent_est);
        auto it = fixed_step.find(node.root_bounds[d].var);
        fp.pure_box[d] = (it != fixed_step.end()) ? (std::min)(full, it->second) : full;
    }
    for (const DimBound &r : dims.rvars) {
        if (auto it = fixed_step.find(r.var); it != fixed_step.end()) {
            fp.rvar_slices[r.var] = it->second;
        }
    }
    return fp;
}

// `.bound_extent()` is attached at placement time from the footprint the placement rule assumed;
// any later change to the anchor's loops (or a mis-modeled anchor box) leaves a bound that no longer
// covers the region Halide requires at the compute_at site, which fails compilation. Re-derives the
// required region from the final anchor loop nest and drops every bound smaller than it. Dropping a
// bound never invalidates a schedule; it only removes a constant-extent hint.
void drop_bounds_not_covering_compute_site(ScheduleTree &tree,
                                           const FuncGraphInfo &dag,
                                           const TraceReport *trace) {
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &spec = tree.funcs[i];
        if (spec.bound_extents.empty() || spec.compute_at_func.empty() ||
            (spec.placement != PlacementKind::ComputeAt &&
             spec.placement != PlacementKind::StoreAtComputeAt)) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        const FuncNode *anchor = dag.find_node(spec.compute_at_func);
        if (anchor == nullptr || anchor->topo_index < 0 ||
            anchor->topo_index >= static_cast<int>(tree.funcs.size())) {
            continue;
        }

        // Union of the producer's required box over every anchor stage that owns the loop; read
        // sites in other Funcs nested inside the anchor are not modeled, so their bounds are kept.
        std::vector<int64_t> required;
        for (const StageScheduleSpec &ast : tree.funcs[anchor->topo_index].stages) {
            std::optional<LoopFootprint> fp = footprint_inside_loop(*anchor, trace, ast, spec.compute_at_var);
            if (!fp.has_value()) {
                continue;
            }
            std::vector<int64_t> box = compute_exact_producer_box_extents(
                dag, node, *anchor, fp->pure_box, &fp->rvar_slices);
            required.resize((std::max)(required.size(), box.size()), 0);
            for (size_t d = 0; d < box.size(); ++d) {
                required[d] = (std::max)(required[d], box[d]);
            }
        }
        if (required.empty()) {
            continue;
        }

        std::vector<BoundExtentSpec> kept;
        for (const BoundExtentSpec &be : spec.bound_extents) {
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
        spec.bound_extents = std::move(kept);
    }

    // Also validate `WrapEdge` register-staging `bound_extents` (`vn.bound_extents`) against the
    // single consumer's final loop nest at `vn.reg_compute_at_var`, dropping stale bounds that
    // could fail `AllocationBoundsInference` inside GPU kernels.
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &spec = tree.funcs[i];
        if (spec.virtual_nodes.empty()) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        for (VirtualStageSpec &vn : spec.virtual_nodes) {
            if (vn.kind != VirtualNodeKind::WrapEdge || !vn.stage_loads_in_registers ||
                vn.bound_extents.empty() || vn.consumer_funcs.size() != 1 ||
                vn.reg_compute_at_var.empty()) {
                continue;
            }
            const FuncNode *cons = dag.find_node(vn.consumer_funcs[0]);
            if (cons == nullptr || cons->topo_index < 0 ||
                cons->topo_index >= static_cast<int>(tree.funcs.size())) {
                continue;
            }
            std::vector<int64_t> required;
            for (const StageScheduleSpec &cst : tree.funcs[cons->topo_index].stages) {
                std::optional<LoopFootprint> fp = footprint_inside_loop(*cons, trace, cst, vn.reg_compute_at_var);
                if (!fp.has_value()) {
                    continue;
                }
                std::vector<int64_t> box = compute_exact_producer_box_extents(
                    dag, node, *cons, fp->pure_box, &fp->rvar_slices);
                required.resize((std::max)(required.size(), box.size()), 0);
                for (size_t d = 0; d < box.size(); ++d) {
                    required[d] = (std::max)(required[d], box[d]);
                }
            }
            if (required.empty()) {
                continue;
            }
            std::vector<BoundExtentSpec> kept_vn_be;
            for (const BoundExtentSpec &be : vn.bound_extents) {
                bool covers = true;
                for (size_t d = 0; d < node.root_bounds.size() && d < required.size(); ++d) {
                    if (node.root_bounds[d].var == be.dim_var) {
                        covers = (be.extent >= required[d]);
                        break;
                    }
                }
                if (covers) {
                    kept_vn_be.push_back(be);
                }
            }
            vn.bound_extents = std::move(kept_vn_be);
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
        if (sim_a.inner_to_outer[k].var != sim_b.inner_to_outer[k].var ||
            sim_a.inner_to_outer[k].annotation != sim_b.inner_to_outer[k].annotation ||
            sim_a.inner_to_outer[k].is_rvar != sim_b.inner_to_outer[k].is_rvar) {
            return false;
        }
    }
    return true;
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
                                          const GrammarTuningConfig &gtune,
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
        spec.virtual_nodes.begin(), spec.virtual_nodes.end(),
        [](const VirtualStageSpec &vn) { return vn.kind == VirtualNodeKind::SplitCone; });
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
        std::vector<VirtualStageSpec> kept_vns;
        for (VirtualStageSpec &vn : spec.virtual_nodes) {
            if (vn.kind == VirtualNodeKind::WrapEdge || vn.kind == VirtualNodeKind::SplitCone) {
                kept_vns.push_back(std::move(vn));
            }
        }
        spec.stages.clear();
        spec.compute_at_func.clear();
        spec.compute_at_var.clear();
        spec.store_at_func.clear();
        spec.store_at_var.clear();
        spec.hoist_storage = false;
        spec.async_producer = false;
        spec.gpu_max_registers = 0;
        spec.memory_type = MemoryType::Auto;
        spec.storage_order.clear();
        spec.align_dim_var.clear();
        spec.align_modulus = 0;
        spec.fold_storage = std::nullopt;
        spec.virtual_nodes = std::move(kept_vns);
        spec.compute_with_func.clear();
        spec.compute_with_var.clear();
        spec.tile_x = 1;
        spec.tile_y = 1;
        spec.unroll_factor = 1;
        return;
    }

    // Output Funcs bind to caller-owned external buffers, so layout/storage mutations are forbidden.
    if (node.is_output) {
        spec.hoist_storage = false;
        spec.async_producer = false;
        spec.memory_type = MemoryType::Auto;
        spec.storage_order.clear();
        spec.align_dim_var.clear();
        spec.align_modulus = 0;
        spec.fold_storage = std::nullopt;
    }

    if (!target.has_feature(Target::CUDA) || spec.gpu_max_registers < 0) {
        spec.gpu_max_registers = 0;
    }
    if (target.has_gpu_feature() ||
        (target.arch == Target::WebAssembly && !target.has_feature(Target::WasmThreads))) {
        spec.async_producer = false;
    }

    if (spec.placement == PlacementKind::ComputeRoot) {
        spec.compute_at_func.clear();
        spec.compute_at_var.clear();
        spec.store_at_func.clear();
        spec.store_at_var.clear();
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
    if (spec.placement != PlacementKind::ComputeAt &&
        spec.placement != PlacementKind::StoreAtComputeAt) {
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

    if (target.has_gpu_feature()) {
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
        if (inside_gpu_thread && spec.memory_type != MemoryType::Register) {
            // Non-register allocations inside `GPUThread` force per-thread global scratch allocations on GPU.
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
                rv_spec.memory_type != MemoryType::Register) {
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
    } else {
        bool inside_cpu_par = false;
        for (int k = 0; k <= comp_pos; ++k) {
            if (lcp[k].annotation == LoopAnnotation::Parallel) {
                inside_cpu_par = true;
                break;
            }
        }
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
                           const Target &target,
                           const FuncScheduleSpec &spec,
                           int n_st) {
    const bool is_gpu = target.has_gpu_feature();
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
// Inputs: `node`, `trace`, `target`, `hw`, `gtune`.
// Side effects: may rebuild `spec`, clear `enclosing_prefix`, and populate `out_scopes`.
void validate_or_rebuild_func_stages(const FuncNode &node,
                                     const TraceReport *trace,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const GrammarTuningConfig &gtune,
                                     FuncScheduleSpec &spec,
                                     std::vector<ScopeEntry> &enclosing_prefix,
                                     std::vector<std::vector<ScopeEntry>> &out_scopes) {
    const int n_st = num_func_stages(node);
    const bool allow_sme = !target.has_gpu_feature() &&
                           target.has_feature(Target::SME2) &&
                           target.sme_streaming_vector_bits() > 0;
    for (StageScheduleSpec &st : spec.stages) {
        if (st.sme_streaming_var.empty()) {
            continue;
        }
        if (!allow_sme) {
            st.sme_streaming_var.clear();
            continue;
        }
        SimulatedStage sim = simulate_stage_loops(node, trace, st);
        if (!sim.valid) {
            st.sme_streaming_var.clear();
            continue;
        }
        bool found_sme_var = (st.sme_streaming_var == "__outermost");
        bool illegal_inner_parallel = false;
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if (sl.annotation == LoopAnnotation::Parallel && !found_sme_var) {
                illegal_inner_parallel = true;
            }
            if (sl.var == st.sme_streaming_var) {
                if (sl.annotation == LoopAnnotation::Parallel) {
                    illegal_inner_parallel = true;
                }
                found_sme_var = true;
            }
        }
        if (!found_sme_var || illegal_inner_parallel) {
            st.sme_streaming_var.clear();
        }
    }
    if (!are_func_stages_valid(node, trace, target, spec, n_st)) {
        spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
        enclosing_prefix.clear();
    }

    spec.tile_x = (std::max)(1, spec.tile_x);
    spec.tile_y = (std::max)(1, spec.tile_y);
    spec.unroll_factor = (std::max)(1, spec.unroll_factor);

    out_scopes.assign((std::max)(1, n_st), enclosing_prefix);
    for (int s = 0; s < n_st; ++s) {
        StageScheduleSpec empty_s;
        empty_s.stage_index = s;
        const StageScheduleSpec *s_ptr = &empty_s;
        for (const StageScheduleSpec &cand_s : spec.stages) {
            if (cand_s.stage_index == s) {
                s_ptr = &cand_s;
                break;
            }
        }
        SimulatedStage sim = simulate_stage_loops(node, trace, *s_ptr);
        std::vector<ScopeEntry> path = enclosing_prefix;
        if (sim.valid) {
            for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                const SimulatedLoop &sl = sim.inner_to_outer[k];
                path.push_back({node.name, sl.var, sl.annotation,
                                sl.is_rvar, sl.origin_rvar, sl.step_extent, sl.total_extent_est});
            }
        }
        out_scopes[s] = std::move(path);
    }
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
    const bool same_nested_compute_at =
        (sa.placement == PlacementKind::ComputeAt || sa.placement == PlacementKind::StoreAtComputeAt) &&
        (sb.placement == PlacementKind::ComputeAt || sb.placement == PlacementKind::StoreAtComputeAt) &&
        sa.compute_at_func == sb.compute_at_func &&
        sa.compute_at_var == sb.compute_at_var;
    const bool same_placement =
        (sa.placement == PlacementKind::ComputeRoot && sb.placement == PlacementKind::ComputeRoot) ||
        same_nested_compute_at;
    if (!same_placement || sa.stages.size() != 1 || sb.stages.size() != 1) {
        return false;
    }

    if (sa.stages[0].sme_streaming_var != sb.stages[0].sme_streaming_var) {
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
        if (match_pos >= 0) {
            if (sim_a.inner_to_outer[k].var != sim_b.inner_to_outer[k].var ||
                sim_a.inner_to_outer[k].annotation != sim_b.inner_to_outer[k].annotation ||
                sim_a.inner_to_outer[k].is_rvar != sim_b.inner_to_outer[k].is_rvar) {
                return false;
            }
        }
    }
    return match_pos >= 0;
}

}  // namespace

void try_apply_sibling_compute_with(ScheduleTree &tree,
                                    const FuncGraphInfo &dag,
                                    const TraceReport *trace,
                                    const Subgraph &sg) {
    std::set<std::string> has_child_computed_at;
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (fs.placement != PlacementKind::ComputeAt &&
            fs.placement != PlacementKind::StoreAtComputeAt) {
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
            const bool both_root =
                (sa.placement == PlacementKind::ComputeRoot && sb.placement == PlacementKind::ComputeRoot);
            const bool both_same_compute_at =
                (sa.placement == PlacementKind::ComputeAt || sa.placement == PlacementKind::StoreAtComputeAt) &&
                (sb.placement == PlacementKind::ComputeAt || sb.placement == PlacementKind::StoreAtComputeAt) &&
                sa.compute_at_func == sb.compute_at_func &&
                sa.compute_at_var == sb.compute_at_var;
            if (!both_root && !both_same_compute_at) {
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
            if (sa.placement == PlacementKind::ComputeAt ||
                sa.placement == PlacementKind::StoreAtComputeAt) {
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
                                           const GrammarTuningConfig &gtune) {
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
    cpu_base.lattice_level = DominanceLatticeLevel::AllRoot;
    cpu_base.allow_inline = false;
    cpu_base.tile_y = 32;
    cpu_base.fuse_outer_parallel = false;
    cpu_base.rdom_strategy = RDomStrategy::RegisterAccum;

    GPUCandidateConfig gpu_base;
    gpu_base.bx = 16;
    gpu_base.by = 16;
    gpu_base.coarsen_x = 1;
    gpu_base.coarsen_y = 1;
    gpu_base.lattice_level = DominanceLatticeLevel::AllRoot;
    gpu_base.allow_inline = false;
    gpu_base.rdom_strategy = RDomStrategy::RegisterAccum;

    apply_canonical_tiling(spec, node, trace, target, hw, cpu_base, gpu_base, gtune);
    apply_rdom_decomposition(spec, node, trace, target, hw, cpu_base, gpu_base, gtune);
    return spec;
}

void apply_hardware_binding_and_legality(ScheduleTree &tree,
                                         const FuncGraphInfo &dag,
                                         const TraceReport *trace,
                                         const Target &target,
                                         const HardwareProfile &hw,
                                         const GrammarTuningConfig &gtune) {
    const int n_funcs = static_cast<int>(dag.nodes.size());
    tree.funcs.resize(n_funcs);
    inline_cheaper_to_recompute(tree, dag);

    for (int i = 0; i < n_funcs; ++i) {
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

        validate_or_rebuild_func_stages(
            node, trace, target, hw, gtune, spec, enclosing_prefix, stage_scopes[i]);
    }

    for (int i = 0; i < n_funcs; ++i) {
        FuncScheduleSpec &sa = tree.funcs[i];

        // Strict `.async()` and `.prefetch()` post-pass legality verification (Extension 4).
        if (sa.async_producer) {
            bool async_ok =
                !target.has_gpu_feature() &&
                !(target.arch == Target::WebAssembly && !target.has_feature(Target::WasmThreads)) &&
                !sa.hoist_storage &&
                sa.placement == PlacementKind::StoreAtComputeAt &&
                sa.fold_storage.has_value() &&
                sa.fold_storage->factor >= 2 &&
                sa.fold_storage->fold_forward &&
                !is_extern_func(dag.nodes[i]) &&
                dag.nodes[i].num_tuple_elements == 1 &&
                num_func_stages(dag.nodes[i]) == 1;
            if (async_ok) {
                for (const StageScheduleSpec &st : sa.stages) {
                    for (const LoopBinding &lb : st.bindings) {
                        if (lb.annotation == LoopAnnotation::Parallel) {
                            async_ok = false;
                            break;
                        }
                    }
                }
            }
            if (async_ok) {
                // Verify no non-inline upstream producer is nested between `store_at` and `compute_at`
                // (`AsyncProducers` `bad_producer_nesting_error` invariant).
                std::vector<int> p_stack = {i};
                std::set<int> seen_up;
                while (!p_stack.empty() && async_ok) {
                    const int cur = p_stack.back();
                    p_stack.pop_back();
                    for (const std::string &up_name : dag.nodes[cur].producers) {
                        const FuncNode *up_n = dag.find_node(up_name);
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
                            async_ok = false;
                            break;
                        }
                    }
                }
            }
            if (!async_ok) {
                sa.async_producer = false;
            }
        }

        for (StageScheduleSpec &st : sa.stages) {
            if (st.prefetches.empty()) {
                continue;
            }
            // Prefetch inside a ComputeAt stage without its own outer row loop widens the
            // enclosing symbolic bounds into a multi-thousand-row inner prefetch loop.
            if (target.has_gpu_feature() || sa.placement != PlacementKind::ComputeRoot) {
                st.prefetches.clear();
                continue;
            }
            SimulatedStage sim = simulate_stage_loops(dag.nodes[i], trace, st);
            std::vector<PrefetchSpec> kept_pf;
            for (const PrefetchSpec &pf : st.prefetches) {
                const FuncNode *tn = dag.find_node(pf.target_func);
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

        if (!sa.specializations.empty() || !sa.param_guards.empty()) {
            // Suppress `.specialize()` when `compute_with` or `.async()` is active, or on >3-subgraph DAGs.
            bool suppress_spec = !sa.compute_with_func.empty() || dag.subgraphs.size() > 3;
            if (!suppress_spec) {
                for (int j = 0; j < n_funcs; ++j) {
                    if (tree.funcs[j].async_producer) {
                        suppress_spec = true;
                        break;
                    }
                }
            }
            if (suppress_spec) {
                sa.specializations.clear();
                sa.param_guards.clear();
            }
        }

        auto is_valid_anchor_scope = [&](const std::string &anc_name, const std::string &at_var, bool allow_gpu_thread) -> bool {
            const FuncNode *anc_n = dag.find_node(anc_name);
            if (!anc_n || is_extern_func(*anc_n) ||
                tree.funcs[anc_n->topo_index].placement == PlacementKind::ComputeInline) {
                return false;
            }
            const bool is_gpu = target.has_gpu_feature();
            for (const auto &spath : stage_scopes[anc_n->topo_index]) {
                bool seen_outer = !is_gpu;
                bool seen_inner_vec_or_thread = false;
                for (const ScopeEntry &se : spath) {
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
                        return true;
                    }
                }
            }
            return false;
        };

        if (!sa.virtual_nodes.empty()) {
            std::vector<VirtualStageSpec> kept_vn;
            for (VirtualStageSpec vn : sa.virtual_nodes) {
                if (vn.kind == VirtualNodeKind::SelfWrapRoot) {
                    if (sa.placement == PlacementKind::ComputeRoot && !dag.nodes[i].is_output) {
                        kept_vn.push_back(std::move(vn));
                    }
                    continue;
                }
                const std::string eff_anchor = vn.effective_anchor_func();
                const bool allow_thread_anchor =
                    (vn.kind == VirtualNodeKind::WrapEdge && vn.memory_type == MemoryType::Register &&
                     vn.stage_loads_in_registers);
                if (!is_valid_anchor_scope(eff_anchor, vn.compute_at_var, allow_thread_anchor) ||
                    (!vn.store_at_var.empty() && !is_valid_anchor_scope(eff_anchor, vn.store_at_var, allow_thread_anchor))) {
                    continue;
                }
                if (vn.kind == VirtualNodeKind::WrapEdge) {
                    if (is_extern_func(dag.nodes[i])) {
                        continue;
                    }
                    bool all_cons_ok = true;
                    const FuncNode *single_cons = nullptr;
                    for (const std::string &cn : vn.consumer_funcs) {
                        const FuncNode *cn_node = dag.find_node(cn);
                        if (!cn_node || cn_node->topo_index == i || is_extern_func(*cn_node) ||
                            tree.funcs[cn_node->topo_index].placement == PlacementKind::ComputeInline) {
                            all_cons_ok = false;
                            break;
                        }
                        // Ensure the consumer itself is nested inside `(eff_anchor, vn.compute_at_var)`
                        // whenever the wrapper is anchored on an outer consumer rather than `cn_node`.
                        if (eff_anchor != cn_node->name) {
                            bool nested_inside_anchor = false;
                            for (const auto &spath : stage_scopes[cn_node->topo_index]) {
                                for (const ScopeEntry &se : spath) {
                                    if (se.func_name == eff_anchor && se.var_name == vn.compute_at_var) {
                                        nested_inside_anchor = true;
                                        break;
                                    }
                                }
                                if (nested_inside_anchor) {
                                    break;
                                }
                            }
                            if (!nested_inside_anchor) {
                                all_cons_ok = false;
                                break;
                            }
                        }
                        single_cons = cn_node;
                    }
                    if (!all_cons_ok) {
                        continue;
                    }
                    if (vn.stage_loads_in_registers) {
                        bool found_reg_scope = false;
                        if (single_cons && vn.consumer_funcs.size() == 1) {
                            for (const auto &spath : stage_scopes[single_cons->topo_index]) {
                                for (const ScopeEntry &se : spath) {
                                    if ((se.func_name == single_cons->name || se.func_name == eff_anchor) &&
                                        se.var_name == vn.reg_compute_at_var) {
                                        found_reg_scope = true;
                                        break;
                                    }
                                }
                                if (found_reg_scope) {
                                    break;
                                }
                            }
                        } else if (vn.consumer_funcs.empty()) {
                            found_reg_scope = is_valid_anchor_scope(eff_anchor, vn.reg_compute_at_var, true);
                        }
                        if (!found_reg_scope) {
                            vn.stage_loads_in_registers = false;
                            vn.reg_compute_at_var.clear();
                        }
                    }
                    if (vn.memory_type == MemoryType::GPUSharedAsync && vn.vec_lanes >= 2) {
                        const FuncNode *anc_n = dag.find_node(eff_anchor);
                        int64_t req_ext0 = 0;
                        if (anc_n && anc_n->topo_index >= 0 &&
                            anc_n->topo_index < static_cast<int>(tree.funcs.size())) {
                            for (const StageScheduleSpec &ast : tree.funcs[anc_n->topo_index].stages) {
                                std::optional<LoopFootprint> fp =
                                    footprint_inside_loop(*anc_n, trace, ast, vn.compute_at_var);
                                if (!fp.has_value()) {
                                    continue;
                                }
                                std::vector<int64_t> box = compute_exact_producer_box_extents(
                                    dag, dag.nodes[i], *anc_n, fp->pure_box, &fp->rvar_slices);
                                if (!box.empty()) {
                                    req_ext0 = (std::max)(req_ext0, box[0]);
                                }
                            }
                        }
                        const int64_t need0 = static_cast<int64_t>((std::max)(2, vn.bx)) *
                                              static_cast<int64_t>(vn.vec_lanes);
                        if (req_ext0 > 0 && (req_ext0 < need0 || (req_ext0 % need0) != 0)) {
                            vn.memory_type = MemoryType::GPUShared;
                        }
                    }
                    if (!vn.compute_with_peer_func.empty()) {
                        const FuncNode *peer_n = dag.find_node(vn.compute_with_peer_func);
                        bool peer_ok = false;
                        if (peer_n && peer_n->topo_index >= 0 && peer_n->topo_index < i &&
                            target.has_gpu_feature() &&
                            dag.nodes[i].root_bounds.size() >= 2 &&
                            peer_n->root_bounds.size() == dag.nodes[i].root_bounds.size() &&
                            !vn.stage_loads_in_registers &&
                            vn.consumer_funcs.size() == 1) {
                            for (const VirtualStageSpec &psi : tree.funcs[peer_n->topo_index].virtual_nodes) {
                                if (psi.kind == VirtualNodeKind::WrapEdge &&
                                    !psi.stage_loads_in_registers &&
                                    psi.compute_with_peer_func.empty() &&
                                    psi.consumer_funcs == vn.consumer_funcs &&
                                    psi.effective_anchor_func() == eff_anchor &&
                                    psi.compute_at_var == vn.compute_at_var &&
                                    psi.bx == vn.bx &&
                                    psi.by == vn.by &&
                                    ((psi.vec_lanes >= 2) == (vn.vec_lanes >= 2))) {
                                    peer_ok = true;
                                    break;
                                }
                            }
                        }
                        if (!peer_ok) {
                            vn.compute_with_peer_func.clear();
                        }
                    }
                }
                kept_vn.push_back(std::move(vn));
            }
            sa.virtual_nodes = std::move(kept_vn);
        }

        if (sa.compute_with_func.empty() ||
            is_valid_compute_with_pair(dag, tree, trace, i, sa)) {
            continue;
        }
        sa.compute_with_func.clear();
        sa.compute_with_var.clear();
        sa.compute_with_align = LoopAlignStrategy::Auto;
    }

    drop_bounds_not_covering_compute_site(tree, dag, trace);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
