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

void stage_static_gpu_thread_dims(const StageScheduleSpec &st, uint64_t dims_out[3]) {
    dims_out[0] = dims_out[1] = dims_out[2] = 1ULL;
    size_t ax = 0;
    for (const LoopBinding &lb : st.bindings) {
        if ((lb.annotation != LoopAnnotation::GPUThread &&
             lb.annotation != LoopAnnotation::GPULane) ||
            ax >= 3) {
            continue;
        }
        uint64_t ext = 1ULL;
        for (const SplitDirective &sp : st.splits) {
            if (sp.inner_var == lb.var && sp.factor > 0) {
                ext = static_cast<uint64_t>(sp.factor);
                break;
            }
        }
        if (ext == 1ULL) {
            for (const SplitDirective &sp_in : st.splits) {
                if (sp_in.outer_var == lb.var && sp_in.factor >= 1) {
                    for (const SplitDirective &sp_out : st.splits) {
                        if (sp_out.inner_var == sp_in.old_var && sp_out.factor >= sp_in.factor) {
                            ext = static_cast<uint64_t>(sp_out.factor / sp_in.factor);
                            break;
                        }
                    }
                    if (ext > 1ULL) {
                        break;
                    }
                }
            }
        }
        dims_out[ax++] = (std::max)(uint64_t{1}, ext);
    }
}

// Enforces Halide's `FuseGPUThreadLoops` component-wise `blockDim` cap across every GPU kernel
// (`ComputeRoot` stage + nested `ComputeAt` stages, and `SelfWrapRoot` wrapper + wrapped stages)
// so Phase 3/4 rewrites and `SelfWrapRoot` never exceed `max_gpu_workgroup_threads`.
void sanitize_gpu_kernel_threadgroup_caps(ScheduleTree &tree,
                                          const FuncGraphInfo &dag,
                                          const TraceReport *trace,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          const HardwareModel &hw_model,
                                          const GrammarConfig &gtune) {
    if (!hw_model.caps.is_gpu) {
        return;
    }
    const uint64_t max_wg = static_cast<uint64_t>(
        (std::max)(64, hw_model.caps.max_gpu_workgroup_threads));

    auto resolve_root_idx = [&](int idx) -> int {
        int cur = idx;
        for (int hop = 0; hop < 32 && cur >= 0 && static_cast<size_t>(cur) < tree.funcs.size(); ++hop) {
            const FuncScheduleSpec &sp = tree.funcs[static_cast<size_t>(cur)];
            if (sp.placement == PlacementKind::ComputeRoot || dag.nodes[static_cast<size_t>(cur)].is_output) {
                return cur;
            }
            if (sp.placement == PlacementKind::ComputeInline || sp.compute_at_func.empty()) {
                return -1;
            }
            const FuncNode *hn = dag.find_node(sp.compute_at_func);
            if (!hn || hn->topo_index == cur) {
                return -1;
            }
            cur = hn->topo_index;
        }
        return -1;
    };

    // 1. Drop any root `SelfWrapRoot` whose merged stage `blockDim` exceeds `max_wg`.
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &fs = tree.funcs[i];
        if (fs.placement != PlacementKind::ComputeRoot || fs.stagings.empty()) {
            continue;
        }
        const bool has_sw = std::any_of(
            fs.stagings.begin(), fs.stagings.end(), [](const StagingSpec &vn) {
                return vn.kind == StagingKind::SelfWrapRoot && vn.anchor_func.empty();
            });
        if (!has_sw) {
            continue;
        }
        uint64_t mx[3] = {1ULL, 1ULL, 1ULL};
        for (const StagingSpec &vn : fs.stagings) {
            if (vn.kind == StagingKind::SelfWrapRoot && vn.anchor_func.empty()) {
                if (vn.scatter_dim >= 1) {
                    mx[0] = (std::max)(mx[0], static_cast<uint64_t>((std::max)(1, vn.scatter_x_tile)));
                    mx[1] = (std::max)(mx[1], static_cast<uint64_t>((std::max)(8, vn.bx)));
                } else {
                    mx[0] = (std::max)(mx[0], static_cast<uint64_t>((std::max)(16, vn.bx)));
                }
            }
        }
        for (const StageScheduleSpec &st : fs.stages) {
            uint64_t sd[3];
            stage_static_gpu_thread_dims(st, sd);
            mx[0] = (std::max)(mx[0], sd[0]);
            mx[1] = (std::max)(mx[1], sd[1]);
            mx[2] = (std::max)(mx[2], sd[2]);
        }
        if (mx[0] * mx[1] * mx[2] > max_wg) {
            fs.stagings.erase(
                std::remove_if(fs.stagings.begin(), fs.stagings.end(),
                               [](const StagingSpec &vn) {
                                   return vn.kind == StagingKind::SelfWrapRoot &&
                                          vn.anchor_func.empty();
                               }),
                fs.stagings.end());
        }
    }

    // 2. Ensure nested `ComputeAt` stages never push their root host's `blockDim` past `max_wg`.
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &fs = tree.funcs[i];
        if (fs.placement != PlacementKind::ComputeAt &&
            fs.placement != PlacementKind::StoreAtComputeAt) {
            continue;
        }
        const int r_idx = resolve_root_idx(static_cast<int>(i));
        if (r_idx < 0 || static_cast<size_t>(r_idx) >= tree.funcs.size()) {
            continue;
        }
        uint64_t host_mx[3] = {1ULL, 1ULL, 1ULL};
        if (!tree.funcs[static_cast<size_t>(r_idx)].stages.empty()) {
            stage_static_gpu_thread_dims(tree.funcs[static_cast<size_t>(r_idx)].stages[0], host_mx);
        }
        bool overflows = false;
        for (const StageScheduleSpec &st : fs.stages) {
            uint64_t sd[3];
            stage_static_gpu_thread_dims(st, sd);
            const uint64_t c0 = (std::max)(host_mx[0], sd[0]);
            const uint64_t c1 = (std::max)(host_mx[1], sd[1]);
            const uint64_t c2 = (std::max)(host_mx[2], sd[2]);
            if (c0 * c1 * c2 > max_wg) {
                overflows = true;
                break;
            }
        }
        if (overflows) {
            fs = build_safe_root_func_spec(dag.nodes[i], trace, target, hw, gtune);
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
                                           const TraceReport *trace,
                                           const std::vector<bool> *active = nullptr) {
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        if (active != nullptr && !(*active)[i]) {
            continue;
        }
        FuncScheduleSpec &spec = tree.funcs[i];
        const bool any_vn_bounds = std::any_of(
            spec.stagings.begin(), spec.stagings.end(),
            [](const StagingSpec &vn) { return !vn.bound_extents.empty(); });
        if (spec.bound_extents.empty() && !any_vn_bounds) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        const std::vector<std::string> p_args = get_pure_storage_args(node);
        auto prune_invalid_bound_dims = [&](std::vector<BoundExtentSpec> &bes) {
            bes.erase(
                std::remove_if(bes.begin(), bes.end(),
                               [&](const BoundExtentSpec &be) {
                                   return be.extent <= 0 ||
                                          std::find(p_args.begin(), p_args.end(), be.dim_var) == p_args.end();
                               }),
                bes.end());
        };
        prune_invalid_bound_dims(spec.bound_extents);

        if (!spec.bound_extents.empty() && spec.placement == PlacementKind::ComputeRoot) {
            spec.bound_extents.erase(
                std::remove_if(spec.bound_extents.begin(), spec.bound_extents.end(),
                               [&](const BoundExtentSpec &be) {
                                   for (size_t d = 0; d < node.root_bounds.size(); ++d) {
                                       if (node.root_bounds[d].var == be.dim_var &&
                                           node.root_bounds[d].is_constant &&
                                           be.extent < node.root_bounds[d].extent_est) {
                                           return true;
                                       }
                                   }
                                   return false;
                               }),
                spec.bound_extents.end());
        }

        if (!spec.bound_extents.empty() && !spec.compute_at_func.empty() &&
            (spec.placement == PlacementKind::ComputeAt ||
             spec.placement == PlacementKind::StoreAtComputeAt)) {
            drop_bounds_not_covering_site(spec.bound_extents, tree, dag, trace, node,
                                          spec.compute_at_func, spec.compute_at_var);
            if (!spec.bound_extents.empty() &&
                spec.placement == PlacementKind::StoreAtComputeAt &&
                !spec.store_at_func.empty() && !spec.store_at_var.empty()) {
                std::vector<int64_t> store_req;
                if (spec.store_at_var == "__root") {
                    for (const DimBound &db : node.root_bounds) {
                        store_req.push_back(db.extent_est);
                    }
                } else if (const FuncNode *s_site = dag.find_node(spec.store_at_func);
                           s_site != nullptr && s_site->topo_index >= 0 &&
                           s_site->topo_index < static_cast<int>(tree.funcs.size())) {
                    store_req = required_producer_box_at(
                        dag, trace, node, *s_site, tree.funcs[s_site->topo_index], spec.store_at_var);
                }
                spec.bound_extents.erase(
                    std::remove_if(spec.bound_extents.begin(), spec.bound_extents.end(),
                                   [&](const BoundExtentSpec &be) {
                                       if (spec.fold_storage.has_value() &&
                                           spec.fold_storage->dim_var == be.dim_var) {
                                           return be.extent < spec.fold_storage->factor;
                                       }
                                       for (size_t d = 0; d < node.root_bounds.size() && d < store_req.size(); ++d) {
                                           if (node.root_bounds[d].var == be.dim_var) {
                                               return be.extent < store_req[d];
                                           }
                                       }
                                       return false;
                                   }),
                    spec.bound_extents.end());
            }
        }
        for (StagingSpec &vn : spec.stagings) {
            prune_invalid_bound_dims(vn.bound_extents);
            if ((vn.kind == StagingKind::WrapEdge || vn.kind == StagingKind::SplitCone) &&
                !vn.bound_extents.empty()) {
                const std::string site_fn =
                    (vn.stage_loads_in_registers && vn.consumer_funcs.size() == 1) ?
                        vn.consumer_funcs[0] :
                        vn.effective_anchor_func();
                const std::string site_var =
                    (vn.stage_loads_in_registers && !vn.reg_compute_at_var.empty()) ?
                        vn.reg_compute_at_var :
                        vn.compute_at_var;
                if (!site_fn.empty() && !site_var.empty()) {
                    drop_bounds_not_covering_site(vn.bound_extents, tree, dag, trace, node,
                                                  site_fn, site_var);
                }
            }
        }
    }
}

bool has_any_specializations(const FuncNode &node, const FuncScheduleSpec &spec) {
    return !spec.specializations.empty() ||
           !spec.param_guards.empty() ||
           !spec.stage_specializations.empty() ||
           node.has_user_specializations;
}

bool compatible_output_domains(const FuncNode &na, const FuncNode &nb) {
    if (na.root_bounds.empty() || na.root_bounds.size() != nb.root_bounds.size()) {
        return false;
    }
    for (size_t d = 0; d < na.root_bounds.size(); ++d) {
        if (na.root_bounds[d].is_constant != nb.root_bounds[d].is_constant ||
            na.root_bounds[d].extent_est != nb.root_bounds[d].extent_est) {
            return false;
        }
    }
    return true;
}

// Returns true if `node` is a single-stage, non-extern, non-wrapper, non-async, unspecialized
// Func with no child computed/stored inside it and a placement eligible for `compute_with` fusion.
bool is_eligible_for_compute_with(const FuncNode &node,
                                  const FuncScheduleSpec &spec,
                                  const std::set<std::string> &has_child_computed_at) {
    if (is_extern_func(node) || node.is_wrapper || num_func_stages(node) != 1 || spec.async_producer) {
        return false;
    }
    if (spec.stages.size() != 1 || has_any_specializations(node, spec) ||
        has_child_computed_at.count(node.name) > 0) {
        return false;
    }
    if (node.is_output) {
        return spec.placement == PlacementKind::ComputeRoot &&
               spec.stagings.empty() &&
               !node.root_bounds.empty();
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

// Returns true if `na` and `nb` read from at least one common producer Func (including through
// inlined intermediates when pairing sibling outputs).
bool shares_common_producer(const FuncGraphInfo &dag,
                            const ScheduleTree &tree,
                            const FuncNode &na,
                            const FuncNode &nb) {
    for (const std::string &pa : na.producers) {
        if (std::find(nb.producers.begin(), nb.producers.end(), pa) != nb.producers.end()) {
            return true;
        }
    }
    if (!na.is_output || !nb.is_output) {
        return false;
    }
    auto collect_effective_producers = [&](const FuncNode &start) {
        std::set<std::string> eff;
        std::vector<const FuncNode *> stack = {&start};
        std::set<int> seen = {start.topo_index};
        while (!stack.empty()) {
            const FuncNode *cur = stack.back();
            stack.pop_back();
            for (const std::string &pname : cur->producers) {
                eff.insert(pname);
                const FuncNode *pn = dag.find_node(pname);
                if (pn != nullptr && pn->topo_index >= 0 &&
                    static_cast<size_t>(pn->topo_index) < tree.funcs.size() &&
                    tree.funcs[pn->topo_index].placement == PlacementKind::ComputeInline &&
                    seen.insert(pn->topo_index).second) {
                    stack.push_back(pn);
                }
            }
        }
        return eff;
    };
    const std::set<std::string> eff_a = collect_effective_producers(na);
    const std::set<std::string> eff_b = collect_effective_producers(nb);
    for (const std::string &pa : eff_a) {
        if (eff_b.count(pa) > 0) {
            return true;
        }
    }
    return eff_a.empty() && eff_b.empty() && !dag.inferred_args.empty();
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
    spec.stage_specializations.clear();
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

// Returns true when `node` must execute on the host CPU despite targeting a GPU backend
// (`CutReason::HostOnlyType` or unsupported 64-bit types on a non-output Func).
bool is_host_only_gpu_func(const FuncNode &node, const HardwareCapabilities &caps) {
    if (!caps.is_gpu || is_extern_func(node)) {
        return false;
    }
    if (node.cut_reason == CutReason::HostOnlyType) {
        return true;
    }
    return !node.is_output &&
           ((node.uses_fp64 && !caps.supports_fp64) ||
            (node.uses_int64 && !caps.supports_int64));
}

// Converts GPU block/thread/lane bindings on `st` to legal host-CPU bindings (`Parallel` on the
// outermost `GPUBlock`, `Serial` on remaining `GPUBlock`s, and `Vectorize` on an inner constant
// dim0 split `<= 8` or `Serial` otherwise).
void convert_gpu_stage_bindings_to_host_cpu(const FuncNode &node,
                                            const TraceReport *trace,
                                            const HardwareCapabilities &caps,
                                            StageScheduleSpec &st) {
    st.target_directives.erase(
        std::remove_if(st.target_directives.begin(), st.target_directives.end(),
                       [](const TargetDirective &td) {
                           return td.kind == TargetDirectiveKind::CUDAMaxRegisters ||
                                  td.kind == TargetDirectiveKind::StoreInTile;
                       }),
        st.target_directives.end());

    const std::vector<std::string> p_args = get_pure_storage_args(node);
    const std::string dim0_var =
        !p_args.empty() ? p_args[0] :
                          (!node.root_bounds.empty() ? node.root_bounds[0].var : std::string{});
    std::set<std::string> dim0_derived_vars;
    if (!dim0_var.empty()) {
        dim0_derived_vars.insert(dim0_var);
        for (const SplitDirective &sp : st.splits) {
            if (!sp.is_rvar && dim0_derived_vars.count(sp.old_var) > 0) {
                dim0_derived_vars.insert(sp.outer_var);
                dim0_derived_vars.insert(sp.inner_var);
            }
        }
    }

    auto is_small_const_dim0_inner_split = [&](const std::string &var) {
        if (dim0_var.empty() || st.use_atomic) {
            return false;
        }
        for (const SplitDirective &sp : st.splits) {
            if (!sp.is_rvar &&
                sp.inner_var == var &&
                dim0_derived_vars.count(sp.old_var) > 0 &&
                sp.symbolic_kind == SymbolicSplitKind::Constant &&
                sp.factor >= 2 && sp.factor <= 8) {
                return true;
            }
        }
        return false;
    };

    SimulatedStage sim = simulate_stage_loops(node, trace, st);
    std::string outermost_block_var;
    if (caps.supports_cpu_threads) {
        if (sim.valid && !sim.inner_to_outer.empty()) {
            for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                const SimulatedLoop &sl = sim.inner_to_outer[static_cast<size_t>(k)];
                if (sl.annotation == LoopAnnotation::Parallel) {
                    continue;
                }
                if (sl.annotation == LoopAnnotation::GPUBlock) {
                    outermost_block_var = sl.var;
                }
                break;
            }
        } else {
            for (auto it = st.bindings.rbegin(); it != st.bindings.rend(); ++it) {
                if (it->annotation == LoopAnnotation::GPUBlock) {
                    outermost_block_var = it->var;
                    break;
                }
            }
        }
    }

    bool has_vec = std::any_of(st.bindings.begin(), st.bindings.end(), [](const LoopBinding &lb) {
        return lb.annotation == LoopAnnotation::Vectorize;
    });

    for (LoopBinding &lb : st.bindings) {
        if (lb.annotation == LoopAnnotation::GPUBlock) {
            if (!outermost_block_var.empty() && lb.var == outermost_block_var) {
                lb.annotation = LoopAnnotation::Parallel;
                outermost_block_var.clear();
            } else {
                lb.annotation = LoopAnnotation::Serial;
            }
        } else if (lb.annotation == LoopAnnotation::GPUThread ||
                   lb.annotation == LoopAnnotation::GPULane) {
            if (!has_vec && !lb.is_rvar && is_small_const_dim0_inner_split(lb.var)) {
                lb.annotation = LoopAnnotation::Vectorize;
                has_vec = true;
            } else {
                lb.annotation = LoopAnnotation::Serial;
            }
        }
    }

    st.bindings.erase(
        std::remove_if(st.bindings.begin(), st.bindings.end(),
                       [](const LoopBinding &lb) {
                           return lb.annotation == LoopAnnotation::Serial &&
                                  lb.partition == Partition::Auto;
                       }),
        st.bindings.end());
}

// Forces a host-only 64-bit `Func` on a GPU target to `ComputeRoot` on the host CPU and strips
// GPU memory types, GPU-only stagings, `CUDAMaxRegisters`/`StoreInTile`, and GPU loop bindings.
void sanitize_host_only_gpu_func(const FuncNode &node,
                                 const TraceReport *trace,
                                 const HardwareCapabilities &caps,
                                 FuncScheduleSpec &spec) {
    spec.placement = PlacementKind::ComputeRoot;
    spec.clear_anchors();
    spec.fold_storage.reset();
    spec.hoist_storage = false;
    spec.async_producer = false;

    if (spec.memory_type == MemoryType::GPUShared ||
        spec.memory_type == MemoryType::GPUSharedAsync ||
        spec.memory_type == MemoryType::Register ||
        spec.memory_type == MemoryType::Tile) {
        spec.memory_type = MemoryType::Auto;
    }

    const bool output_type_unsupported =
        node.output_types.empty() ||
        std::any_of(node.output_types.begin(), node.output_types.end(),
                    [&](const Type &t) { return !caps.supports_device_type(t); });
    spec.stagings.erase(
        std::remove_if(spec.stagings.begin(), spec.stagings.end(),
                       [&](const StagingSpec &vn) {
                           return output_type_unsupported ||
                                  vn.kind == StagingKind::SelfWrapRoot ||
                                  vn.kind == StagingKind::SplitCone ||
                                  vn.memory_type == MemoryType::GPUShared ||
                                  vn.memory_type == MemoryType::GPUSharedAsync ||
                                  vn.memory_type == MemoryType::Register ||
                                  vn.memory_type == MemoryType::Tile;
                       }),
        spec.stagings.end());

    spec.target_directives.erase(
        std::remove_if(spec.target_directives.begin(), spec.target_directives.end(),
                       [](const TargetDirective &td) {
                           return td.kind == TargetDirectiveKind::CUDAMaxRegisters ||
                                  td.kind == TargetDirectiveKind::StoreInTile;
                       }),
        spec.target_directives.end());

    for (StageScheduleSpec &st : spec.stages) {
        convert_gpu_stage_bindings_to_host_cpu(node, trace, caps, st);
    }
    for (StageSpecialization &ss : spec.stage_specializations) {
        if (ss.stage_override.has_value()) {
            convert_gpu_stage_bindings_to_host_cpu(node, trace, caps, *ss.stage_override);
        }
    }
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

    const HardwareCapabilities target_caps = HardwareCapabilities::from_target(target);
    if (is_host_only_gpu_func(node, target_caps)) {
        sanitize_host_only_gpu_func(node, trace, target_caps, spec);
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
    if (!inside_gpu_block &&
        (spec.memory_type == MemoryType::GPUShared ||
         spec.memory_type == MemoryType::GPUSharedAsync)) {
        return false;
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

// Sanitizes symbolic split kinds and cleans up nonexistent or GPU `never_partition_all`
// `LoopBinding` entries on a single `StageScheduleSpec`.
void sanitize_stage_splits_and_bindings(const FuncNode &node,
                                        const TraceReport *trace,
                                        const HardwareCapabilities &caps,
                                        PlacementKind placement,
                                        bool never_partition_all,
                                        StageScheduleSpec &st) {
    std::set<std::string> vec_or_unroll_vars;
    for (const LoopBinding &lb : st.bindings) {
        if (lb.annotation == LoopAnnotation::Vectorize || lb.annotation == LoopAnnotation::Unroll) {
            vec_or_unroll_vars.insert(lb.var);
        }
    }
    for (SplitDirective &sp : st.splits) {
        if (sp.symbolic_kind != SymbolicSplitKind::Constant &&
            (sp.is_rvar ||
             placement != PlacementKind::ComputeRoot ||
             st.stage_index != 0 ||
             caps.is_gpu ||
             vec_or_unroll_vars.count(sp.inner_var) > 0)) {
            sp.symbolic_kind = SymbolicSplitKind::Constant;
            sp.min_work_units = 0;
            sp.target_tasks = 0;
        }
    }

    const int n_st = num_func_stages(node);
    if (st.stage_index < 0 || st.stage_index >= n_st) {
        return;
    }

    StageScheduleSpec shape_only = st;
    shape_only.bindings.clear();
    const SimulatedStage shape_sim = simulate_stage_loops(node, trace, shape_only);
    if (!shape_sim.valid) {
        return;
    }

    std::set<std::string> valid_vars;
    for (const SimulatedLoop &sl : shape_sim.inner_to_outer) {
        valid_vars.insert(sl.var);
    }

    const bool has_gpu_binding = std::any_of(
        st.bindings.begin(), st.bindings.end(),
        [&](const LoopBinding &lb) {
            return valid_vars.count(lb.var) > 0 &&
                   (lb.annotation == LoopAnnotation::GPUBlock ||
                    lb.annotation == LoopAnnotation::GPUThread ||
                    lb.annotation == LoopAnnotation::GPULane);
        });

    std::vector<LoopBinding> kept_bindings;
    kept_bindings.reserve(st.bindings.size());
    for (LoopBinding lb : st.bindings) {
        if (valid_vars.count(lb.var) == 0) {
            continue;
        }
        if (has_gpu_binding && never_partition_all) {
            lb.partition = Partition::Auto;
        }
        if (lb.annotation == LoopAnnotation::Serial && lb.partition == Partition::Auto) {
            continue;
        }
        kept_bindings.push_back(std::move(lb));
    }
    st.bindings = std::move(kept_bindings);
}

void sanitize_func_stage_bindings_and_splits(const FuncNode &node,
                                             const TraceReport *trace,
                                             const HardwareCapabilities &caps,
                                             FuncScheduleSpec &spec) {
    for (StageScheduleSpec &st : spec.stages) {
        sanitize_stage_splits_and_bindings(
            node, trace, caps, spec.placement, spec.never_partition_all, st);
    }
}

// Sanitizes `spec.stage_specializations`, dropping entries with empty guards or out-of-range
// `stage_index` and normalizing `stage_override` tail strategies, symbolic splits, and bindings.
void sanitize_stage_specializations(const FuncNode &node,
                                    const TraceReport *trace,
                                    const HardwareCapabilities &caps,
                                    FuncScheduleSpec &spec) {
    if (spec.stage_specializations.empty()) {
        return;
    }
    if (is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
        spec.stage_specializations.clear();
        return;
    }
    const int n_st = num_func_stages(node);
    std::vector<StageSpecialization> kept;
    kept.reserve(spec.stage_specializations.size());
    for (StageSpecialization &ss : spec.stage_specializations) {
        ss.guards.erase(
            std::remove_if(ss.guards.begin(), ss.guards.end(),
                           [](const GuardAtom &ga) {
                               if (ga.kind == GuardKind::ScalarEq || ga.kind == GuardKind::ScalarLe) {
                                   return ga.param_name.empty();
                               }
                               return ga.dim_index < 0;
                           }),
            ss.guards.end());
        if (ss.guards.empty() || ss.stage_index < 0 || ss.stage_index >= n_st) {
            continue;
        }
        if (ss.stage_override.has_value()) {
            ss.stage_override->stage_index = ss.stage_index;
            ss.stage_override->rfactor = RFactorSpec{};
            for (SplitDirective &osd : ss.stage_override->splits) {
                osd.tail = sanitize_tail_strategy(osd.tail, osd.is_rvar, ss.stage_index);
            }
            sanitize_stage_splits_and_bindings(
                node, trace, caps, spec.placement, spec.never_partition_all, *ss.stage_override);
        }
        kept.push_back(std::move(ss));
    }
    spec.stage_specializations = std::move(kept);
}

// Checks that every stage in `spec.stages` has a valid index, simulates cleanly, obeys
// 3D GPU block/thread limits, and keeps CPU `Parallel` loops outermost.
// Inputs: `node`, `trace`, `target`, `spec`, `n_st`. Outputs: bool. Side effects: none.
bool are_func_stages_valid(const FuncNode &node,
                           const TraceReport *trace,
                           const HardwareModel &hw_model,
                           const HardwareCapabilities &target_caps,
                           const FuncScheduleSpec &spec,
                           int n_st) {
    const bool is_gpu = hw_model.caps.is_gpu && !is_host_only_gpu_func(node, target_caps);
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
                } else if (seen_cpu_par && sl.total_extent_est > 1 &&
                           !(sl.is_rvar && st.allow_race_conditions)) {
                    // Non-parallel loops outside a Parallel loop cause repeated thread-pool dispatch
                    // (except unit-extent pure loops and sequential outer RVars over an injective scatter).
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
    const HardwareCapabilities target_caps = HardwareCapabilities::from_target(target);
    sanitize_func_stage_bindings_and_splits(node, trace, target_caps, spec);
    for (StageScheduleSpec &st : spec.stages) {
        st.target_directives.erase(
            std::remove_if(st.target_directives.begin(), st.target_directives.end(),
                           [&](const TargetDirective &td) {
                               return td.kind == TargetDirectiveKind::SMEStreaming &&
                                      !is_legal_sme_var(st, td.var_name);
                           }),
            st.target_directives.end());
    }
    if (!are_func_stages_valid(node, trace, hw_model, target_caps, spec, n_st)) {
        spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
        enclosing_prefix.clear();
    }

    spec.tile_x = (std::max)(1, spec.tile_x);
    spec.tile_y = (std::max)(1, spec.tile_y);
    spec.unroll_factor = (std::max)(1, spec.unroll_factor);

    out_scopes = build_stage_scope_paths(node, spec, trace, enclosing_prefix);
}

// Verifies that `sa`'s `compute_with` target exists, shares placement, is eligible and
// cycle-free, and matches loop names, annotations, and RVar flags from `compute_with_var` outward.
bool is_valid_compute_with_pair(const FuncGraphInfo &dag,
                                const ScheduleTree &tree,
                                const TraceReport *trace,
                                int func_idx,
                                const FuncScheduleSpec &sa,
                                const std::set<std::string> &has_child_computed_at,
                                int max_output_peers) {
    const FuncNode &na = dag.nodes[func_idx];
    const FuncNode *nb = dag.find_node(sa.compute_with_func);
    if (nb == nullptr || nb->topo_index == func_idx ||
        nb->topo_index < 0 || static_cast<size_t>(nb->topo_index) >= tree.funcs.size()) {
        return false;
    }
    const FuncScheduleSpec &sb = tree.funcs[nb->topo_index];
    if (!is_eligible_for_compute_with(na, sa, has_child_computed_at) ||
        !is_eligible_for_compute_with(*nb, sb, has_child_computed_at)) {
        return false;
    }
    if (na.is_output != nb->is_output) {
        return false;
    }
    if (na.is_output && (max_output_peers < 2 || !compatible_output_domains(na, *nb))) {
        return false;
    }
    if (has_transitive_path(dag, func_idx, nb->topo_index) ||
        has_transitive_path(dag, nb->topo_index, func_idx)) {
        return false;
    }

    // Reject `compute_with` cycles (`f0 -> f1 -> ... -> f0`).
    {
        std::set<int> visited_chain = {func_idx};
        const FuncNode *cur = nb;
        while (cur != nullptr) {
            if (!visited_chain.insert(cur->topo_index).second) {
                return false;
            }
            if (cur->topo_index < 0 || static_cast<size_t>(cur->topo_index) >= tree.funcs.size()) {
                return false;
            }
            const std::string &next_name = tree.funcs[cur->topo_index].compute_with_func;
            cur = next_name.empty() ? nullptr : dag.find_node(next_name);
        }
    }

    if (!share_compute_site(sa, sb) || sa.stages.size() != 1 || sb.stages.size() != 1) {
        return false;
    }
    if (sa.stages[0].sme_streaming_var() != sb.stages[0].sme_streaming_var()) {
        return false;
    }
    SimulatedStage sim_a = simulate_stage_loops(na, trace, sa.stages[0]);
    SimulatedStage sim_b = simulate_stage_loops(*nb, trace, sb.stages[0]);
    if (!sim_a.valid || !sim_b.valid) {
        return false;
    }

    int pos_a = -1;
    for (int k = 0; k < static_cast<int>(sim_a.inner_to_outer.size()); ++k) {
        if (sim_a.inner_to_outer[k].var == sa.compute_with_var) {
            pos_a = k;
            break;
        }
    }
    int pos_b = -1;
    for (int k = 0; k < static_cast<int>(sim_b.inner_to_outer.size()); ++k) {
        if (sim_b.inner_to_outer[k].var == sa.compute_with_var) {
            pos_b = k;
            break;
        }
    }
    if (pos_a < 0 || pos_b < 0) {
        return false;
    }
    const int n_fused_a = static_cast<int>(sim_a.inner_to_outer.size()) - pos_a;
    const int n_fused_b = static_cast<int>(sim_b.inner_to_outer.size()) - pos_b;
    if (n_fused_a != n_fused_b || n_fused_a < 1) {
        return false;
    }
    for (int off = 0; off < n_fused_a; ++off) {
        if (!same_loop_shape(sim_a.inner_to_outer[pos_a + off], sim_b.inner_to_outer[pos_b + off])) {
            return false;
        }
    }
    return true;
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

// Drops `.specialize()`, parameter guards, and stage specializations on Func `func_idx` when it
// participates in `compute_with`, when any Func in `tree` is `.async()`, or on DAGs with > 3 subgraphs.
void suppress_unsafe_specializations(const DirectiveCheckContext &ctx, ScheduleTree &tree, int func_idx) {
    FuncScheduleSpec &sa = tree.funcs[func_idx];
    if (sa.specializations.empty() && sa.param_guards.empty() && sa.stage_specializations.empty()) {
        return;
    }
    const bool any_async = std::any_of(tree.funcs.begin(), tree.funcs.end(),
                                       [](const FuncScheduleSpec &f) { return f.async_producer; });
    const bool in_compute_with =
        !sa.compute_with_func.empty() ||
        (!sa.func_name.empty() &&
         std::any_of(tree.funcs.begin(), tree.funcs.end(),
                     [&](const FuncScheduleSpec &f) { return f.compute_with_func == sa.func_name; }));
    if (in_compute_with || ctx.dag.subgraphs.size() > 3 || any_async) {
        sa.specializations.clear();
        sa.param_guards.clear();
        sa.stage_specializations.clear();
    }
}

bool reads_boundary_clamp_inline(const FuncGraphInfo &dag,
                                 const ScheduleTree &tree,
                                 int func_idx) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= dag.nodes.size()) {
        return false;
    }
    if (dag.nodes[static_cast<size_t>(func_idx)].has_boundary_clamp_select) {
        return true;
    }
    std::vector<int> stack = {func_idx};
    std::set<int> seen = {func_idx};
    while (!stack.empty()) {
        const int cur = stack.back();
        stack.pop_back();
        for (const std::string &pname : dag.nodes[static_cast<size_t>(cur)].producers) {
            const FuncNode *pn = dag.find_node(pname);
            if (pn == nullptr || pn->topo_index < 0 ||
                static_cast<size_t>(pn->topo_index) >= tree.funcs.size() ||
                !seen.insert(pn->topo_index).second) {
                continue;
            }
            if (tree.funcs[static_cast<size_t>(pn->topo_index)].placement ==
                PlacementKind::ComputeInline) {
                if (pn->has_boundary_clamp_select) {
                    return true;
                }
                stack.push_back(pn->topo_index);
            }
        }
    }
    return false;
}

void promote_clamped_update_simd_partitions(const FuncGraphInfo &dag,
                                            ScheduleTree &tree,
                                            const HardwareCapabilities &caps,
                                            const GrammarConfig &gtune,
                                            const std::vector<bool> *active = nullptr) {
    if (caps.is_gpu || !is_directive_allowed(gtune, ScheduleDirective::Partition)) {
        return;
    }
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        if (active != nullptr && !(*active)[i]) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        if (is_extern_func(node) ||
            spec.placement == PlacementKind::ComputeInline ||
            spec.has_lock(ScheduleLock::Stages) ||
            spec.never_partition_all ||
            node.stages.size() < 2) {
            continue;
        }
        bool checked_clamp = false;
        bool has_clamp = false;
        for (StageScheduleSpec &st : spec.stages) {
            if (st.stage_index < 1 || static_cast<size_t>(st.stage_index) >= node.stages.size()) {
                continue;
            }
            for (LoopBinding &lb : st.bindings) {
                if (lb.annotation == LoopAnnotation::Vectorize && lb.partition == Partition::Auto) {
                    if (!checked_clamp) {
                        has_clamp = reads_boundary_clamp_inline(dag, tree, static_cast<int>(i));
                        checked_clamp = true;
                    }
                    if (has_clamp) {
                        lb.partition = Partition::Always;
                    }
                }
            }
        }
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
    if (vn.kind == StagingKind::FactorReduction) {
        if (vn.stage_index < 1) {
            return false;
        }
        const StageScheduleSpec *rf_st = find_stage_spec(tree.funcs[func_idx], vn.stage_index);
        if (rf_st == nullptr || !rf_st->rfactor.enabled) {
            return false;
        }
        if (vn.anchor_func.empty()) {
            return vn.align_modulus > 0 ||
                   vn.memory_type != MemoryType::Auto ||
                   (ctx.caps.is_gpu && vn.bx >= 2);
        }
        return !vn.compute_at_var.empty() &&
               is_valid_anchor_scope(ctx, tree, vn.anchor_func, vn.compute_at_var, false) &&
               (vn.store_at_var.empty() ||
                is_valid_anchor_scope(ctx, tree, vn.anchor_func, vn.store_at_var, false));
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
    try_apply_sibling_compute_with(
        tree, dag, trace, sg, TacticsConfig{}.max_output_compute_with_peers);
}

void try_apply_sibling_compute_with(ScheduleTree &tree,
                                    const FuncGraphInfo &dag,
                                    const TraceReport *trace,
                                    const Subgraph &sg,
                                    int max_output_peers) {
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
        if (already_paired.count(idx_a) > 0 ||
            idx_a < 0 || static_cast<size_t>(idx_a) >= dag.nodes.size() ||
            static_cast<size_t>(idx_a) >= tree.funcs.size()) {
            continue;
        }
        const FuncNode &na = dag.nodes[idx_a];
        const FuncScheduleSpec &sa = tree.funcs[idx_a];
        if (!sa.compute_with_func.empty() ||
            !is_eligible_for_compute_with(na, sa, has_child_computed_at)) {
            continue;
        }
        if (na.is_output && max_output_peers < 2) {
            continue;
        }

        SimulatedStage sim_a = simulate_stage_loops(na, trace, sa.stages[0]);
        if (!sim_a.valid || sim_a.inner_to_outer.size() < 2) {
            continue;
        }

        std::vector<int> group = {idx_a};
        const size_t max_group = na.is_output ? static_cast<size_t>(max_output_peers) : size_t{2};

        for (size_t j = i + 1; j < sg.func_indices.size() && group.size() < max_group; ++j) {
            const int idx_b = sg.func_indices[j];
            if (already_paired.count(idx_b) > 0 ||
                idx_b < 0 || static_cast<size_t>(idx_b) >= dag.nodes.size() ||
                static_cast<size_t>(idx_b) >= tree.funcs.size()) {
                continue;
            }
            const FuncNode &nb = dag.nodes[idx_b];
            const FuncScheduleSpec &sb = tree.funcs[idx_b];
            if (na.is_output != nb.is_output ||
                !sb.compute_with_func.empty() ||
                !is_eligible_for_compute_with(nb, sb, has_child_computed_at)) {
                continue;
            }
            if (na.is_output && !compatible_output_domains(na, nb)) {
                continue;
            }
            if (!share_compute_site(sa, sb)) {
                continue;
            }
            bool dep_conflict = false;
            for (int gm : group) {
                if (has_transitive_path(dag, gm, idx_b) || has_transitive_path(dag, idx_b, gm)) {
                    dep_conflict = true;
                    break;
                }
            }
            if (dep_conflict) {
                continue;
            }
            if (!shares_common_producer(dag, tree, na, nb)) {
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

            group.push_back(idx_b);
        }

        if (group.size() >= 2) {
            // Fuse earlier peers into the last peer in topological order at the loop immediately
            // outside the innermost vectorized loop.
            const int sink_idx = group.back();
            const std::string &sink_name = dag.nodes[sink_idx].name;
            const std::string &cw_var = sim_a.inner_to_outer[1].var;
            for (size_t m = 0; m + 1 < group.size(); ++m) {
                FuncScheduleSpec &ms = tree.funcs[group[m]];
                ms.compute_with_func = sink_name;
                ms.compute_with_var = cw_var;
                ms.compute_with_align = LoopAlignStrategy::Auto;
            }
            for (int gm : group) {
                already_paired.insert(gm);
            }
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
    const HardwareCapabilities target_caps = HardwareCapabilities::from_target(target);
    if (is_host_only_gpu_func(node, target_caps)) {
        sanitize_host_only_gpu_func(node, trace, target_caps, spec);
    }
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
    for (LoopBinding b : st.bindings) {
        if (removed.count(b.var) > 0) {
            continue;
        }
        const std::optional<ScheduleDirective> dir = directive_for(b.annotation);
        if (dir.has_value() && !allow(*dir)) {
            b.annotation = LoopAnnotation::Serial;
        }
        if (!allow(ScheduleDirective::Partition)) {
            b.partition = Partition::Auto;
        }
        if (b.annotation == LoopAnnotation::Serial && b.partition == Partition::Auto) {
            continue;
        }
        kept_bindings.push_back(std::move(b));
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
        if (vn.kind == StagingKind::FactorReduction) {
            if (!vn.anchor_func.empty() &&
                (!allow(ScheduleDirective::ComputeAt) || var_removed(eff_anc, vn.compute_at_var))) {
                continue;
            }
            if (!allow(ScheduleDirective::GPUBlocks) || !allow(ScheduleDirective::GPUThreads)) {
                vn.bx = 0;
            }
        } else if (vn.kind != StagingKind::SelfWrapRoot &&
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
        vn.bound_extents.erase(
            std::remove_if(vn.bound_extents.begin(), vn.bound_extents.end(),
                           [&](const BoundExtentSpec &be) {
                               return !allow(directive_for(be));
                           }),
            vn.bound_extents.end());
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
    sa.bound_extents.erase(
        std::remove_if(sa.bound_extents.begin(), sa.bound_extents.end(),
                       [&](const BoundExtentSpec &be) {
                           return !allow(directive_for(be));
                       }),
        sa.bound_extents.end());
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
        sa.stage_specializations.clear();
    } else {
        for (StageSpecialization &ss : sa.stage_specializations) {
            if (ss.stage_override.has_value()) {
                std::set<std::string> spec_removed;
                strip_disallowed_stage_directives(*ss.stage_override, mask, spec_removed);
            }
        }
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
        sa.stage_specializations.clear();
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

std::vector<bool> build_dirty_legalize_closure(const FuncGraphInfo &dag,
                                               const ScheduleTree &tree,
                                               const std::set<std::string> &dirty_funcs) {
    const int n_funcs = static_cast<int>(dag.nodes.size());
    std::vector<bool> active(static_cast<size_t>(n_funcs), false);
    std::set<int> dirty_sgs;
    auto mark_idx = [&](int idx) -> bool {
        if (idx >= 0 && idx < n_funcs && !active[static_cast<size_t>(idx)]) {
            active[static_cast<size_t>(idx)] = true;
            return true;
        }
        return false;
    };
    auto mark_name = [&](const std::string &nm) -> bool {
        if (!nm.empty()) {
            if (const FuncNode *fn = dag.find_node(nm)) {
                return mark_idx(fn->topo_index);
            }
        }
        return false;
    };

    for (const std::string &fn : dirty_funcs) {
        if (const FuncNode *node = dag.find_node(fn)) {
            mark_idx(node->topo_index);
            if (node->subgraph_id >= 0) {
                dirty_sgs.insert(node->subgraph_id);
            }
        }
    }
    for (int sg_id : dirty_sgs) {
        if (sg_id >= 0 && static_cast<size_t>(sg_id) < dag.subgraphs.size()) {
            for (int idx : dag.subgraphs[static_cast<size_t>(sg_id)].func_indices) {
                mark_idx(idx);
            }
        }
    }
    // Include 1-hop DAG neighbors of the subgraph(s) so cross-cut producer/consumer edges have
    // valid `stage_scopes` for LCA and staging verification.
    const std::vector<bool> seed_active = active;
    for (int i = 0; i < n_funcs; ++i) {
        if (!seed_active[static_cast<size_t>(i)]) {
            continue;
        }
        for (const std::string &pn : dag.nodes[static_cast<size_t>(i)].producers) {
            mark_name(pn);
        }
        for (const std::string &cn : dag.nodes[static_cast<size_t>(i)].consumers) {
            mark_name(cn);
        }
    }

    // Close upward and downward over schedule anchors, `compute_with` peers, and `ComputeInline` chains.
    bool changed = true;
    while (changed) {
        changed = false;
        for (int i = 0; i < n_funcs; ++i) {
            const FuncScheduleSpec &sp = tree.funcs[static_cast<size_t>(i)];
            const FuncNode &fn = dag.nodes[static_cast<size_t>(i)];
            if (active[static_cast<size_t>(i)]) {
                changed |= mark_name(sp.compute_at_func);
                changed |= mark_name(sp.store_at_func);
                changed |= mark_name(sp.compute_with_func);
                for (const StagingSpec &vn : sp.stagings) {
                    changed |= mark_name(vn.effective_anchor_func());
                    changed |= mark_name(vn.compute_with_peer_func);
                    for (const std::string &cn : vn.consumer_funcs) {
                        changed |= mark_name(cn);
                    }
                }
                if (sp.placement == PlacementKind::ComputeInline) {
                    for (const std::string &pn : fn.producers) {
                        changed |= mark_name(pn);
                    }
                    for (const std::string &cn : fn.consumers) {
                        changed |= mark_name(cn);
                    }
                }
            } else {
                auto is_marked = [&](const std::string &nm) {
                    if (nm.empty()) {
                        return false;
                    }
                    const FuncNode *tn = dag.find_node(nm);
                    return tn != nullptr && tn->topo_index >= 0 && tn->topo_index < n_funcs &&
                           active[static_cast<size_t>(tn->topo_index)];
                };
                bool touches_active = is_marked(sp.compute_at_func) ||
                                      is_marked(sp.store_at_func) ||
                                      is_marked(sp.compute_with_func);
                for (const StagingSpec &vn : sp.stagings) {
                    touches_active |= is_marked(vn.effective_anchor_func()) ||
                                      is_marked(vn.compute_with_peer_func);
                    for (const std::string &cn : vn.consumer_funcs) {
                        touches_active |= is_marked(cn);
                    }
                }
                if (touches_active) {
                    changed |= mark_idx(i);
                }
            }
        }
    }
    return active;
}

void legalize_schedule(ScheduleTree &tree,
                       const FuncGraphInfo &dag,
                       const TraceReport *trace,
                       const Target &target,
                       const HardwareProfile &hw,
                       const TuningConfig &tuning,
                       const std::set<std::string> *dirty_funcs) {
    const GrammarConfig &gtune = tuning.grammar;
    const int n_funcs = static_cast<int>(dag.nodes.size());
    tree.funcs.resize(n_funcs);
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);

    const bool use_dirty_scope =
        dirty_funcs != nullptr && !dirty_funcs->empty() &&
        dag.subgraphs.size() > 1 && is_all_directives_allowed(gtune);
    const std::vector<bool> active =
        use_dirty_scope ? build_dirty_legalize_closure(dag, tree, *dirty_funcs) :
                          std::vector<bool>(static_cast<size_t>(n_funcs), true);
    const std::vector<bool> *active_ptr = use_dirty_scope ? &active : nullptr;

    const bool allow_inline = is_directive_allowed(gtune, ScheduleDirective::ComputeInline);
    for (int i = 0; i < n_funcs; ++i) {
        if (!active[static_cast<size_t>(i)]) {
            continue;
        }
        if (!allow_inline && tree.funcs[i].placement == PlacementKind::ComputeInline) {
            tree.funcs[i].placement = PlacementKind::ComputeRoot;
        }
        normalize_func_placement_and_storage(
            i, dag.nodes[i], trace, target, hw, gtune, tree.funcs[i]);
    }

    std::vector<std::vector<std::vector<ScopeEntry>>> stage_scopes(n_funcs);
    for (int i = n_funcs - 1; i >= 0; --i) {
        if (!active[static_cast<size_t>(i)]) {
            continue;
        }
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
        if (!active[static_cast<size_t>(i)]) {
            continue;
        }
        repair_fold_storage_factor(ctx, tree, i);
        FuncScheduleSpec &sa = tree.funcs[i];
        if (sa.async_producer && !is_async_producer_legal(ctx, tree, i)) {
            sa.async_producer = false;
        }
    }
    for (int i = 0; i < n_funcs; ++i) {
        if (!active[static_cast<size_t>(i)]) {
            continue;
        }
        FuncScheduleSpec &sa = tree.funcs[i];
        prune_illegal_prefetches(ctx, tree, i);
        sanitize_stage_specializations(dag.nodes[i], trace, target_caps, sa);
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
    }

    std::set<std::string> has_child_computed_at;
    for (int i = 0; i < n_funcs; ++i) {
        if (use_dirty_scope && !active[static_cast<size_t>(i)]) {
            continue;
        }
        const FuncScheduleSpec &fs = tree.funcs[static_cast<size_t>(i)];
        if (!is_nested_placement(fs)) {
            continue;
        }
        has_child_computed_at.insert(fs.compute_at_func);
        if (!fs.store_at_func.empty()) {
            has_child_computed_at.insert(fs.store_at_func);
        }
    }
    const int max_out_cw_peers = tuning.tactics.max_output_compute_with_peers;
    std::map<int, int> output_cw_peer_count;
    for (int i = 0; i < n_funcs; ++i) {
        if (!active[static_cast<size_t>(i)]) {
            continue;
        }
        FuncScheduleSpec &sa = tree.funcs[i];
        if (sa.compute_with_func.empty()) {
            continue;
        }
        bool valid = is_valid_compute_with_pair(
            dag, tree, trace, i, sa, has_child_computed_at, max_out_cw_peers);
        if (valid && dag.nodes[i].is_output) {
            const FuncNode *sink = dag.find_node(sa.compute_with_func);
            while (sink != nullptr &&
                   sink->topo_index >= 0 &&
                   static_cast<size_t>(sink->topo_index) < tree.funcs.size() &&
                   !tree.funcs[sink->topo_index].compute_with_func.empty()) {
                sink = dag.find_node(tree.funcs[sink->topo_index].compute_with_func);
            }
            const int sink_idx = sink != nullptr ? sink->topo_index : i;
            int &peers = output_cw_peer_count[sink_idx];
            if (peers == 0) {
                peers = 1;  // Count the sink output itself.
            }
            if (peers + 1 > max_out_cw_peers) {
                valid = false;
            } else {
                ++peers;
            }
        }
        if (!valid) {
            sa.compute_with_func.clear();
            sa.compute_with_var.clear();
            sa.compute_with_align = LoopAlignStrategy::Auto;
        }
    }

    if (hw_model.caps.is_gpu) {
        sanitize_gpu_lane_extents(tree, dag, hw_model);
        sanitize_gpu_kernel_threadgroup_caps(tree, dag, trace, target, hw, hw_model, gtune);
    }
    sanitize_tile_memory_allocations(tree, dag, trace, target, hw, gtune);
    promote_clamped_update_simd_partitions(dag, tree, target_caps, gtune, active_ptr);
    enforce_allowed_directives(tree, dag, gtune);
    if (!is_all_directives_allowed(gtune)) {
        for (int i = 0; i < n_funcs; ++i) {
            sanitize_func_stage_bindings_and_splits(dag.nodes[i], trace, target_caps, tree.funcs[i]);
            sanitize_stage_specializations(dag.nodes[i], trace, target_caps, tree.funcs[i]);
        }
    }
    drop_bounds_not_covering_compute_site(tree, dag, trace, active_ptr);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
