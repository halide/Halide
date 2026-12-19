#include "synthesis/Legalize.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "schedule/Directives.h"
#include "schedule/Simulation.h"
#include "synthesis/Rewrites.h"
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

template<typename T, typename Pred>
void erase_if(std::vector<T> &v, Pred &&pred) {
    v.erase(std::remove_if(v.begin(), v.end(), std::forward<Pred>(pred)), v.end());
}

bool is_func_active(const FuncBitSet *active_mask, int idx) {
    return active_mask == nullptr || active_mask->test(idx);
}

bool is_gpu_device_mem(MemoryType m) {
    return m == MemoryType::GPUShared || m == MemoryType::GPUSharedAsync ||
           m == MemoryType::Register || m == MemoryType::Tile;
}

bool is_gpu_only_directive(TargetDirectiveKind k) {
    return k == TargetDirectiveKind::CUDAMaxRegisters || k == TargetDirectiveKind::StoreInTile;
}

void demote_stage_gpu_lanes(StageScheduleSpec &st) {
    for (LoopBinding &lb : st.bindings) {
        if (lb.annotation == LoopAnnotation::GPULane) {
            lb.annotation = LoopAnnotation::GPUThread;
        }
    }
}

void clear_compute_with_spec(FuncScheduleSpec &spec) {
    spec.compute_with_func.clear();
    spec.compute_with_var.clear();
    spec.compute_with_align = LoopAlignStrategy::Auto;
}

// Drops bounds on `node` smaller than Halide requires at `(site_func, at_var)`, or clears all
// hints if `node` also has realized read sites outside `site_func`.
void drop_bounds_not_covering_site(std::vector<BoundExtentSpec> &bounds, const ScheduleTree &tree,
                                   const FuncGraphInfo &dag, const TraceReport *trace,
                                   const FuncNode &node, const std::string &site_func,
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

int resolve_gpu_thread_binding_extent(const StageScheduleSpec &st, const std::string &var) {
    for (const SplitDirective &sp : st.splits) {
        if (sp.inner_var == var && sp.factor > 0) {
            return sp.factor;
        }
    }
    for (const SplitDirective &sp_in : st.splits) {
        if (sp_in.outer_var == var && sp_in.factor >= 1) {
            for (const SplitDirective &sp_out : st.splits) {
                if (sp_out.inner_var == sp_in.old_var && sp_out.factor >= sp_in.factor) {
                    return sp_out.factor / sp_in.factor;
                }
            }
        }
    }
    return 0;
}

int first_gpu_thread_extent(const StageScheduleSpec &st) {
    for (const LoopBinding &lb : st.bindings) {
        if (lb.annotation == LoopAnnotation::GPUThread ||
            lb.annotation == LoopAnnotation::GPULane) {
            return resolve_gpu_thread_binding_extent(st, lb.var);
        }
    }
    return -1;
}

bool is_nested_placement(const FuncScheduleSpec &spec) {
    return spec.placement == PlacementKind::ComputeAt ||
           spec.placement == PlacementKind::StoreAtComputeAt;
}

// Downgrade `GPULane` to `GPUThread` whenever any stage in the same kernel widens the first
// `GPUThread` axis past `warp_width`.
void sanitize_gpu_lane_extents(ScheduleTree &tree, const FuncGraphInfo &dag,
                               const HardwareModel &hw_model) {
    if (!hw_model.caps.is_gpu) {
        return;
    }
    const int warp = (std::max)(1, hw_model.caps.warp_width);
    FuncBitSet hosts_over_warp(dag.nodes.size());
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &fs = tree.funcs[i];
        if (fs.placement == PlacementKind::ComputeInline || fs.stages.empty()) {
            continue;
        }
        const bool is_attached = is_nested_placement(fs) && !fs.compute_at_func.empty();
        const bool has_self_wrap =
            std::any_of(fs.stagings.begin(), fs.stagings.end(),
                        [](const StagingSpec &vn) { return vn.kind == StagingKind::SelfWrapRoot; });
        for (StageScheduleSpec &st : fs.stages) {
            const int ext = first_gpu_thread_extent(st);
            if (ext < 0) {
                continue;
            }
            if (ext == 0 || ext > warp) {
                if (is_attached) {
                    if (const FuncId hid = dag.find_node_index(fs.compute_at_func);
                        hid != kInvalidFuncId) {
                        hosts_over_warp.set(hid);
                    }
                }
                if (has_self_wrap) {
                    hosts_over_warp.set(static_cast<int>(i));
                }
                demote_stage_gpu_lanes(st);
            }
        }
        if (has_self_wrap) {
            for (const StagingSpec &vn : fs.stagings) {
                if (vn.kind == StagingKind::SelfWrapRoot && vn.bx > warp) {
                    hosts_over_warp.set(static_cast<int>(i));
                }
            }
        }
    }
    hosts_over_warp.for_each([&](FuncId id) {
        if (FuncScheduleSpec *fs = tree.spec_at(id)) {
            for (StageScheduleSpec &st : fs->stages) {
                demote_stage_gpu_lanes(st);
            }
        }
    });
}

void stage_static_gpu_thread_dims(const StageScheduleSpec &st, uint64_t dims_out[3]) {
    dims_out[0] = dims_out[1] = dims_out[2] = 1ULL;
    size_t ax = 0;
    for (const LoopBinding &lb : st.bindings) {
        if ((lb.annotation == LoopAnnotation::GPUThread ||
             lb.annotation == LoopAnnotation::GPULane) &&
            ax < 3) {
            dims_out[ax++] =
                static_cast<uint64_t>((std::max)(1, resolve_gpu_thread_binding_extent(st, lb.var)));
        }
    }
}

bool halve_stage_gpu_thread_axis(StageScheduleSpec &st, size_t target_axis) {
    size_t ax = 0;
    for (const LoopBinding &lb : st.bindings) {
        if (lb.annotation != LoopAnnotation::GPUThread &&
            lb.annotation != LoopAnnotation::GPULane) {
            continue;
        }
        if (ax++ != target_axis) {
            continue;
        }
        for (SplitDirective &sp : st.splits) {
            if (sp.inner_var == lb.var && sp.factor >= 2) {
                sp.factor = (std::max)(1, sp.factor / 2);
                return true;
            }
        }
        for (const SplitDirective &sp_in : st.splits) {
            if (sp_in.outer_var == lb.var && sp_in.factor >= 1) {
                for (SplitDirective &sp_out : st.splits) {
                    if (sp_out.inner_var == sp_in.old_var &&
                        sp_out.factor >= 2 * sp_in.factor) {
                        const int next_thr = (std::max)(1, (sp_out.factor / sp_in.factor) / 2);
                        sp_out.factor = next_thr * sp_in.factor;
                        return true;
                    }
                }
            }
        }
        return false;
    }
    return false;
}

void sanitize_gpu_kernel_threadgroup_caps(ScheduleTree &tree, const FuncGraphInfo &dag,
                                          const TraceReport *trace, const Target &target,
                                          const HardwareProfile &hw, const HardwareModel &hw_model,
                                          const GrammarConfig &gtune) {
    if (!hw_model.caps.is_gpu) {
        return;
    }
    const uint64_t max_wg =
        static_cast<uint64_t>((std::max)(64, hw_model.caps.max_gpu_workgroup_threads));

    auto resolve_root_idx = [&](int idx) -> int {
        for (int cur = idx, hop = 0;
             hop < 32 && cur >= 0 && static_cast<size_t>(cur) < tree.funcs.size(); ++hop) {
            const FuncScheduleSpec &sp = tree.funcs[cur];
            if (sp.placement == PlacementKind::ComputeRoot || dag.nodes[cur].is_output) {
                return cur;
            }
            if (sp.placement == PlacementKind::ComputeInline || sp.compute_at_func.empty()) {
                return -1;
            }
            const FuncId hid = dag.find_node_index(sp.compute_at_func);
            if (hid == kInvalidFuncId || hid == cur) {
                return -1;
            }
            cur = hid;
        }
        return -1;
    };

    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &fs = tree.funcs[i];
        if (fs.placement != PlacementKind::ComputeRoot || fs.stagings.empty()) {
            continue;
        }
        uint64_t mx[3] = {1ULL, 1ULL, 1ULL};
        bool has_sw = false;
        for (const StagingSpec &vn : fs.stagings) {
            if (vn.kind == StagingKind::SelfWrapRoot && vn.anchor_func.empty()) {
                has_sw = true;
                if (!vn.wrapper_stages.empty()) {
                    for (const StageScheduleSpec &wst : vn.wrapper_stages) {
                        uint64_t sd[3];
                        stage_static_gpu_thread_dims(wst, sd);
                        for (int k = 0; k < 3; ++k) {
                            mx[k] = (std::max)(mx[k], sd[k]);
                        }
                    }
                } else if (vn.scatter_dim >= 1) {
                    mx[0] =
                        (std::max)(mx[0], static_cast<uint64_t>((std::max)(1, vn.scatter_x_tile)));
                    mx[1] = (std::max)(mx[1], static_cast<uint64_t>((std::max)(8, vn.bx)));
                } else {
                    mx[0] = (std::max)(mx[0], static_cast<uint64_t>((std::max)(16, vn.bx)));
                }
            }
        }
        if (!has_sw) {
            continue;
        }
        for (const StageScheduleSpec &st : fs.stages) {
            uint64_t sd[3];
            stage_static_gpu_thread_dims(st, sd);
            for (int k = 0; k < 3; ++k) {
                mx[k] = (std::max)(mx[k], sd[k]);
            }
        }
        if (mx[0] * mx[1] * mx[2] > max_wg) {
            erase_if(fs.stagings, [](const StagingSpec &vn) {
                return vn.kind == StagingKind::SelfWrapRoot && vn.anchor_func.empty();
            });
        }
    }

    std::vector<std::array<uint64_t, 3>> kernel_mx(
        tree.funcs.size(), std::array<uint64_t, 3>{1ULL, 1ULL, 1ULL});
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        const FuncScheduleSpec &fs = tree.funcs[i];
        if (fs.placement == PlacementKind::ComputeRoot) {
            for (const StageScheduleSpec &st : fs.stages) {
                uint64_t sd[3];
                stage_static_gpu_thread_dims(st, sd);
                for (int k = 0; k < 3; ++k) {
                    kernel_mx[i][k] = (std::max)(kernel_mx[i][k], sd[k]);
                }
            }
        }
    }

    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &fs = tree.funcs[i];
        if (!is_nested_placement(fs)) {
            continue;
        }
        const int r_idx = resolve_root_idx(static_cast<int>(i));
        if (r_idx < 0 || static_cast<size_t>(r_idx) >= tree.funcs.size()) {
            continue;
        }
        auto &hmx = kernel_mx[static_cast<size_t>(r_idx)];
        const bool overflows =
            std::any_of(fs.stages.begin(), fs.stages.end(), [&](const StageScheduleSpec &st) {
                uint64_t sd[3];
                stage_static_gpu_thread_dims(st, sd);
                return (std::max)(hmx[0], sd[0]) * (std::max)(hmx[1], sd[1]) *
                           (std::max)(hmx[2], sd[2]) >
                       max_wg;
            });
        if (overflows) {
            fs = build_safe_root_func_spec(dag.nodes[i], trace, target, hw, gtune);
        } else {
            for (const StageScheduleSpec &st : fs.stages) {
                uint64_t sd[3];
                stage_static_gpu_thread_dims(st, sd);
                for (int k = 0; k < 3; ++k) {
                    hmx[k] = (std::max)(hmx[k], sd[k]);
                }
            }
        }
    }

    // Clamp or drop `WrapEdge` / `SplitCone` GPU staging wrappers (including explicit
    // `wrapper_stages` and recursive `nested_stagings`) whose threads widen their enclosing
    // kernel's component-wise `FuseGPUThreadLoops` product past `max_wg`.
    std::function<bool(StagingSpec &, size_t, int)> clamp_staging_threads =
        [&](StagingSpec &vn, size_t n_dims, int inherited_r_idx) -> bool {
        int r_idx = inherited_r_idx;
        if (const FuncNode *an = dag.find_node(vn.effective_anchor_func())) {
            r_idx = resolve_root_idx(an->topo_index);
        } else if (!vn.consumer_funcs.empty()) {
            if (const FuncNode *cn = dag.find_node(vn.consumer_funcs[0])) {
                r_idx = resolve_root_idx(cn->topo_index);
            }
        }

        if ((vn.kind == StagingKind::WrapEdge || vn.kind == StagingKind::SplitCone) &&
            r_idx >= 0 && static_cast<size_t>(r_idx) < kernel_mx.size()) {
            auto &hmx = kernel_mx[static_cast<size_t>(r_idx)];
            if (!vn.wrapper_stages.empty()) {
                for (StageScheduleSpec &wst : vn.wrapper_stages) {
                    uint64_t sd[3];
                    stage_static_gpu_thread_dims(wst, sd);
                    while ((std::max)(hmx[0], sd[0]) * (std::max)(hmx[1], sd[1]) *
                               (std::max)(hmx[2], sd[2]) >
                           max_wg) {
                        bool halved = false;
                        for (int k = 2; k >= 0; --k) {
                            if (sd[k] > hmx[k] && sd[k] >= 2 &&
                                halve_stage_gpu_thread_axis(wst, static_cast<size_t>(k))) {
                                halved = true;
                                break;
                            }
                        }
                        if (!halved) {
                            return true;
                        }
                        stage_static_gpu_thread_dims(wst, sd);
                    }
                    for (int k = 0; k < 3; ++k) {
                        hmx[k] = (std::max)(hmx[k], sd[k]);
                    }
                }
            } else if (vn.memory_type != MemoryType::Register) {
                uint64_t wx = static_cast<uint64_t>((std::max)(2, vn.bx));
                uint64_t wy = (n_dims >= 2 && vn.by >= 2) ? static_cast<uint64_t>(vn.by) : 1ULL;
                while ((std::max)(hmx[0], wx) * (std::max)(hmx[1], wy) * hmx[2] > max_wg) {
                    if (wy > hmx[1] && vn.by >= 2) {
                        vn.by = (std::max)(1, vn.by / 2);
                        wy = vn.by >= 2 ? static_cast<uint64_t>(vn.by) : 1ULL;
                    } else if (wx > hmx[0] && vn.bx > 2) {
                        vn.bx = (std::max)(2, vn.bx / 2);
                        wx = static_cast<uint64_t>(vn.bx);
                    } else {
                        return true;
                    }
                }
                hmx[0] = (std::max)(hmx[0], wx);
                hmx[1] = (std::max)(hmx[1], wy);
            }
        }

        erase_if(vn.nested_stagings, [&](StagingSpec &child) {
            return clamp_staging_threads(child, n_dims, r_idx);
        });
        return false;
    };

    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &fs = tree.funcs[i];
        if (fs.stagings.empty()) {
            continue;
        }
        const FuncNode &pnode = dag.nodes[i];
        const size_t n_dims = (std::max)({pnode.root_bounds.size(),
                                          pnode.pure_args.size(),
                                          static_cast<size_t>(pnode.func.has_pure_definition() ? pnode.func.dimensions() : 0)});
        erase_if(fs.stagings, [&](StagingSpec &vn) {
            return clamp_staging_threads(vn, n_dims, -1);
        });
    }
}

// `MemoryType::Tile` MMA lowering (`ExtractWMMAOperations` / `ExtractTileOperations`) rejects
// stores with runtime tail predicates. If a `Tile` Func's anchor or update RVar lacks constant
// tile-divisible bounds, demote the `Tile` allocation and rebuild its stages safely.
void sanitize_tile_memory_allocations(ScheduleTree &tree, const FuncGraphInfo &dag,
                                      const TraceReport *trace, const Target &target,
                                      const HardwareProfile &hw, const GrammarConfig &gtune) {
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        FuncScheduleSpec &fs = tree.funcs[i];
        if (fs.memory_type != MemoryType::Tile) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        const FuncNode *anchor =
            fs.compute_at_func.empty() ? nullptr : dag.find_node(fs.compute_at_func);
        bool tile_bounds_ok =
            (anchor != nullptr && anchor->root_bounds.size() >= 2 &&
             anchor->root_bounds[0].is_constant && anchor->root_bounds[1].is_constant &&
             node.stages.size() >= 2 && !node.stages[1].rvars.empty() &&
             node.stages[1].rvars[0].is_constant);
        if (tile_bounds_ok) {
            if (const FuncScheduleSpec *aspec = tree.spec_for(*anchor);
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
                    if (sp.is_rvar && sp.factor > 1 && sp.old_var == node.stages[1].rvars[0].var &&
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

void drop_bounds_not_covering_compute_site(ScheduleTree &tree, const FuncGraphInfo &dag,
                                           const TraceReport *trace,
                                           const FuncBitSet *active_mask = nullptr) {
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        if (!is_func_active(active_mask, static_cast<int>(i))) {
            continue;
        }
        FuncScheduleSpec &spec = tree.funcs[i];
        const bool any_vn_bounds =
            std::any_of(spec.stagings.begin(), spec.stagings.end(),
                        [](const StagingSpec &vn) { return !vn.bound_extents.empty(); });
        if (spec.bound_extents.empty() && !any_vn_bounds) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        const std::vector<std::string> p_args = get_pure_storage_args(node);
        auto prune_invalid_bound_dims = [&](std::vector<BoundExtentSpec> &bes) {
            erase_if(bes, [&](const BoundExtentSpec &be) {
                return be.extent <= 0 ||
                       std::find(p_args.begin(), p_args.end(), be.dim_var) == p_args.end();
            });
        };
        prune_invalid_bound_dims(spec.bound_extents);

        if (!spec.bound_extents.empty() && spec.placement == PlacementKind::ComputeRoot) {
            erase_if(spec.bound_extents, [&](const BoundExtentSpec &be) {
                for (const DimBound &db : node.root_bounds) {
                    if (db.var == be.dim_var && db.is_constant && be.extent < db.extent_est) {
                        return true;
                    }
                }
                return false;
            });
        }

        if (!spec.bound_extents.empty() && !spec.compute_at_func.empty() &&
            (spec.placement == PlacementKind::ComputeAt ||
             spec.placement == PlacementKind::StoreAtComputeAt)) {
            drop_bounds_not_covering_site(spec.bound_extents, tree, dag, trace, node,
                                          spec.compute_at_func, spec.compute_at_var);
            if (!spec.bound_extents.empty() && spec.placement == PlacementKind::StoreAtComputeAt &&
                !spec.store_at_func.empty() && !spec.store_at_var.empty()) {
                std::vector<int64_t> store_req;
                if (spec.store_at_var == "__root") {
                    for (const DimBound &db : node.root_bounds) {
                        store_req.push_back(db.extent_est);
                    }
                } else if (const FuncNode *s_site = dag.find_node(spec.store_at_func);
                           s_site != nullptr && s_site->topo_index >= 0 &&
                           s_site->topo_index < static_cast<int>(tree.funcs.size())) {
                    store_req =
                        required_producer_box_at(dag, trace, node, *s_site,
                                                 tree.funcs[s_site->topo_index], spec.store_at_var);
                }
                erase_if(spec.bound_extents, [&](const BoundExtentSpec &be) {
                    if (spec.fold_storage.has_value() && spec.fold_storage->dim_var == be.dim_var) {
                        return be.extent < spec.fold_storage->factor;
                    }
                    for (size_t d = 0; d < node.root_bounds.size() && d < store_req.size(); ++d) {
                        if (node.root_bounds[d].var == be.dim_var) {
                            return be.extent < store_req[d];
                        }
                    }
                    return false;
                });
            }
        }
        auto is_valid_staging_bound_dim = [&](const std::string &dv) {
            if (dv.size() >= 2 && dv[0] == '$' &&
                std::isdigit(static_cast<unsigned char>(dv[1]))) {
                const int d = std::atoi(dv.c_str() + 1);
                return d >= 0 && static_cast<size_t>(d) < p_args.size();
            }
            return std::find(p_args.begin(), p_args.end(), dv) != p_args.end();
        };
        std::function<void(StagingSpec &, const std::string &)> prune_staging_bounds =
            [&](StagingSpec &vn, const std::string &inherited_anchor) {
                erase_if(vn.bound_extents, [&](const BoundExtentSpec &be) {
                    return be.extent <= 0 || !is_valid_staging_bound_dim(be.dim_var);
                });
                const std::string eff_anchor =
                    !vn.effective_anchor_func().empty() ? vn.effective_anchor_func() : inherited_anchor;
                if ((vn.kind == StagingKind::WrapEdge || vn.kind == StagingKind::SplitCone) &&
                    !vn.bound_extents.empty()) {
                    const std::string site_fn =
                        (vn.stage_loads_in_registers && vn.nested_stagings.empty() &&
                         vn.consumer_funcs.size() == 1) ?
                            vn.consumer_funcs[0] :
                            eff_anchor;
                    const std::string site_var =
                        (vn.stage_loads_in_registers && vn.nested_stagings.empty() &&
                         !vn.reg_compute_at_var.empty()) ?
                            vn.reg_compute_at_var :
                            vn.compute_at_var;
                    if (!site_fn.empty() && !site_var.empty()) {
                        drop_bounds_not_covering_site(vn.bound_extents, tree, dag, trace, node,
                                                      site_fn, site_var);
                    }
                }
                for (StagingSpec &child : vn.nested_stagings) {
                    prune_staging_bounds(child, eff_anchor);
                }
            };
        for (StagingSpec &vn : spec.stagings) {
            prune_staging_bounds(vn, std::string{});
        }
    }
}

bool has_any_specializations(const FuncNode &node, const FuncScheduleSpec &spec) {
    return !spec.stage_specializations.empty() || node.has_user_specializations;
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

bool is_eligible_for_compute_with(const FuncNode &node, const FuncScheduleSpec &spec,
                                  const FuncBitSet &has_child_computed_at) {
    if (is_extern_func(node) || node.is_wrapper || num_func_stages(node) != 1 ||
        spec.async_producer || spec.stages.size() != 1 || has_any_specializations(node, spec) ||
        has_child_computed_at.test(node.topo_index)) {
        return false;
    }
    if (node.is_output) {
        return spec.placement == PlacementKind::ComputeRoot && spec.stagings.empty() &&
               !node.root_bounds.empty();
    }
    return spec.placement == PlacementKind::ComputeRoot || is_nested_placement(spec);
}

bool share_compute_site(const FuncScheduleSpec &sa, const FuncScheduleSpec &sb) {
    if (sa.placement == PlacementKind::ComputeRoot && sb.placement == PlacementKind::ComputeRoot) {
        return true;
    }
    return is_nested_placement(sa) && is_nested_placement(sb) &&
           sa.compute_at_func == sb.compute_at_func && sa.compute_at_var == sb.compute_at_var;
}

bool same_loop_shape(const SimulatedLoop &a, const SimulatedLoop &b) {
    return a.var == b.var && a.annotation == b.annotation && a.is_rvar == b.is_rvar;
}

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
        if (sta.fuses[k].var1 != stb.fuses[k].var1 || sta.fuses[k].var2 != stb.fuses[k].var2 ||
            sta.fuses[k].fused_var != stb.fuses[k].fused_var) {
            return false;
        }
    }
    return true;
}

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
    erase_if(spec.target_directives, [](const TargetDirective &td) {
        return td.kind == TargetDirectiveKind::CUDAMaxRegisters;
    });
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
           ((node.uses_fp64 && !caps.supports_fp64) || (node.uses_int64 && !caps.supports_int64));
}

// Converts GPU block/thread/lane bindings on `st` to legal host-CPU bindings (`Parallel` on the
// outermost `GPUBlock`, `Serial` on remaining `GPUBlock`s, and `Vectorize` on an inner constant
// dim0 split `<= 8` or `Serial` otherwise).
void convert_gpu_stage_bindings_to_host_cpu(const FuncNode &node, const TraceReport *trace,
                                            const HardwareCapabilities &caps,
                                            StageScheduleSpec &st) {
    erase_if(st.target_directives,
             [](const TargetDirective &td) { return is_gpu_only_directive(td.kind); });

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
            if (!sp.is_rvar && sp.inner_var == var && dim0_derived_vars.count(sp.old_var) > 0 &&
                sp.symbolic_kind == SymbolicSplitKind::Constant && sp.factor >= 2 &&
                sp.factor <= 8) {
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
                const SimulatedLoop &sl = sim.inner_to_outer[k];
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

    erase_if(st.bindings, [](const LoopBinding &lb) {
        return lb.annotation == LoopAnnotation::Serial && lb.partition == Partition::Auto;
    });
}

// Forces a host-only 64-bit `Func` on a GPU target to `ComputeRoot` on the host CPU and strips
// GPU memory types, GPU-only stagings, `CUDAMaxRegisters`/`StoreInTile`, and GPU loop bindings.
void sanitize_host_only_gpu_func(const FuncNode &node, const TraceReport *trace,
                                 const HardwareCapabilities &caps, FuncScheduleSpec &spec) {
    spec.placement = PlacementKind::ComputeRoot;
    spec.clear_anchors();
    spec.fold_storage.reset();
    spec.hoist_storage = false;
    spec.async_producer = false;

    if (is_gpu_device_mem(spec.memory_type)) {
        spec.memory_type = MemoryType::Auto;
    }

    const bool output_type_unsupported =
        node.output_types.empty() ||
        std::any_of(node.output_types.begin(), node.output_types.end(),
                    [&](const Type &t) { return !caps.supports_device_type(t); });
    erase_if(spec.stagings, [&](const StagingSpec &vn) {
        return output_type_unsupported || vn.kind == StagingKind::SelfWrapRoot ||
               vn.kind == StagingKind::SplitCone || is_gpu_device_mem(vn.memory_type);
    });
    erase_if(spec.target_directives,
             [](const TargetDirective &td) { return is_gpu_only_directive(td.kind); });

    for (StageScheduleSpec &st : spec.stages) {
        convert_gpu_stage_bindings_to_host_cpu(node, trace, caps, st);
    }
    for (StageSpecialization &ss : spec.stage_specializations) {
        if (ss.stage_override.has_value()) {
            convert_gpu_stage_bindings_to_host_cpu(node, trace, caps, *ss.stage_override);
        }
    }
}

void normalize_func_placement_and_storage(int func_index, const FuncNode &node,
                                          const TraceReport *trace, const Target &target,
                                          const HardwareProfile &hw, const GrammarConfig &gtune,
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
    const bool has_split_cone =
        std::any_of(spec.stagings.begin(), spec.stagings.end(),
                    [](const StagingSpec &vn) { return vn.kind == StagingKind::SplitCone; });
    const bool allow_soft_cut_clone_dissolution =
        (!is_hard_semantic_cut_node(node) && has_split_cone);
    if ((node.is_output || (node.is_structural_cut && !allow_soft_cut_clone_dissolution)) &&
        spec.placement != PlacementKind::ComputeRoot && !spec.has_lock(ScheduleLock::Placement)) {
        spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
        return;
    }

    if (spec.placement == PlacementKind::ComputeInline) {
        if (!can_inline_func(node)) {
            spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
            return;
        }
        std::vector<StagingSpec> kept_vns = std::move(spec.stagings);
        erase_if(kept_vns, [](const StagingSpec &vn) {
            return vn.kind != StagingKind::WrapEdge && vn.kind != StagingKind::SplitCone;
        });
        clear_materialization_fields(spec);
        spec.stagings = std::move(kept_vns);
        return;
    }

    if (node.is_output) {
        clear_storage_directives(spec);
    }

    const TargetDirectiveRegistry &dir_reg = TargetDirectiveRegistry::instance();
    erase_if(spec.target_directives, [&](const TargetDirective &td) {
        const TargetDirectiveHandler *h = dir_reg.find(td.kind);
        return h != nullptr && h->validate_func &&
               !h->validate_func(td, node.is_output, target_caps);
    });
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
        spec.store_at_func == spec.compute_at_func && spec.store_at_var == spec.compute_at_var) {
        spec.placement = PlacementKind::ComputeAt;
        spec.store_at_func.clear();
        spec.store_at_var.clear();
        spec.async_producer = false;
    }

    const std::vector<std::string> p_args = get_pure_storage_args(node);
    if (!spec.storage_order.empty()) {
        bool storage_ok =
            spec.storage_order.size() >= 2 && spec.storage_order.size() <= p_args.size();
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
        if (spec.placement != PlacementKind::StoreAtComputeAt || spec.fold_storage->factor < 2 ||
            std::find(p_args.begin(), p_args.end(), spec.fold_storage->dim_var) == p_args.end()) {
            spec.fold_storage = std::nullopt;
        }
    }
}

bool sanitize_gpu_nested_scope(const FuncGraphInfo &dag, const ScheduleTree &tree,
                               const std::vector<ScopeEntry> &lcp, int comp_pos,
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
    if (!inside_gpu_block && (spec.memory_type == MemoryType::GPUShared ||
                              spec.memory_type == MemoryType::GPUSharedAsync)) {
        return false;
    }
    if (inside_gpu_thread && spec.memory_type != MemoryType::Register &&
        spec.memory_type != MemoryType::Tile) {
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
                lb.annotation =
                    inside_gpu_thread ? LoopAnnotation::Serial : LoopAnnotation::GPUThread;
            }
            if (inside_gpu_thread && (lb.annotation == LoopAnnotation::GPUThread ||
                                      lb.annotation == LoopAnnotation::GPULane ||
                                      lb.annotation == LoopAnnotation::Parallel)) {
                lb.annotation = LoopAnnotation::Serial;
            }
        }
    }
    return true;
}

bool verify_lca_scope_and_sanitize_gpu_nesting(
    const FuncGraphInfo &dag, const ScheduleTree &tree, int func_idx,
    const std::vector<std::vector<std::vector<ScopeEntry>>> &stage_scopes, const Target &target,
    FuncScheduleSpec &spec, std::vector<ScopeEntry> &enclosing_prefix) {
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
        if (c_idx < 0 || c_idx >= n_funcs || is_extern_func(dag.nodes[c_idx]) || c_st < 0 ||
            c_st >= static_cast<int>(stage_scopes[c_idx].size())) {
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
        if (spec.store_at_func != spec.compute_at_func || store_pos < 0 || store_pos >= comp_pos) {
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
        const bool inside_cpu_par =
            std::any_of(lcp.begin(), lcp.begin() + comp_pos + 1, [](const ScopeEntry &se) {
                return se.annotation == LoopAnnotation::Parallel;
            });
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

void sanitize_stage_splits_and_bindings(const FuncNode &node, const TraceReport *trace,
                                        const HardwareCapabilities &caps, PlacementKind placement,
                                        bool never_partition_all, StageScheduleSpec &st) {
    std::set<std::string> vec_or_unroll_vars;
    for (const LoopBinding &lb : st.bindings) {
        if (lb.annotation == LoopAnnotation::Vectorize || lb.annotation == LoopAnnotation::Unroll) {
            vec_or_unroll_vars.insert(lb.var);
        }
    }
    for (SplitDirective &sp : st.splits) {
        if (sp.symbolic_kind != SymbolicSplitKind::Constant &&
            (sp.is_rvar || placement != PlacementKind::ComputeRoot || st.stage_index != 0 ||
             caps.is_gpu || vec_or_unroll_vars.count(sp.inner_var) > 0)) {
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

    const bool has_gpu_binding =
        std::any_of(st.bindings.begin(), st.bindings.end(), [&](const LoopBinding &lb) {
            return valid_vars.count(lb.var) > 0 && (lb.annotation == LoopAnnotation::GPUBlock ||
                                                    lb.annotation == LoopAnnotation::GPUThread ||
                                                    lb.annotation == LoopAnnotation::GPULane);
        });

    erase_if(st.bindings, [&](LoopBinding &lb) {
        if (valid_vars.count(lb.var) == 0) {
            return true;
        }
        if (has_gpu_binding && never_partition_all) {
            lb.partition = Partition::Auto;
        }
        return lb.annotation == LoopAnnotation::Serial && lb.partition == Partition::Auto;
    });
}

void sanitize_func_stage_bindings_and_splits(const FuncNode &node, const TraceReport *trace,
                                             const HardwareCapabilities &caps,
                                             FuncScheduleSpec &spec) {
    for (StageScheduleSpec &st : spec.stages) {
        sanitize_stage_splits_and_bindings(node, trace, caps, spec.placement,
                                           spec.never_partition_all, st);
    }
}

void sanitize_stage_specializations(const FuncNode &node, const TraceReport *trace,
                                    const HardwareCapabilities &caps, FuncScheduleSpec &spec) {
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
        erase_if(ss.guards, [&](const GuardAtom &ga) {
            if (ga.param_name.empty() && !node.is_output) {
                return true;
            }
            switch (ga.kind) {
            case GuardKind::ScalarEq:
            case GuardKind::ScalarLe:
                return ga.param_name.empty();
            case GuardKind::DimEq:
            case GuardKind::DimAtLeast:
                return ga.dim_index < 0 || ga.value < 1;
            case GuardKind::DimModulus:
                return ga.dim_index < 0 || ga.value < 2;
            case GuardKind::StrideEq:
                return ga.dim_index < 0;
            }
            return true;
        });
        if (ss.guards.empty() || ss.stage_index < 0 || ss.stage_index >= n_st) {
            continue;
        }
        if (ss.stage_override.has_value()) {
            ss.stage_override->stage_index = ss.stage_index;
            ss.stage_override->rfactor = RFactorSpec{};
            for (SplitDirective &osd : ss.stage_override->splits) {
                osd.tail = sanitize_tail_strategy(osd.tail, osd.is_rvar, ss.stage_index);
            }
            sanitize_stage_splits_and_bindings(node, trace, caps, spec.placement,
                                               spec.never_partition_all, *ss.stage_override);
        }
        kept.push_back(std::move(ss));
    }
    spec.stage_specializations = std::move(kept);
}

bool are_func_stages_valid(const FuncNode &node, const TraceReport *trace,
                           const HardwareModel &hw_model, const HardwareCapabilities &target_caps,
                           const FuncScheduleSpec &spec, int n_st) {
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
                    return false;
                }
                seen_gpu_thread = true;
            } else {
                if (is_gpu && seen_gpu_block) {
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
                    return false;
                }
            }
        }
        if (n_blocks > 3 || n_threads > 3 ||
            (is_gpu && spec.placement == PlacementKind::ComputeRoot && n_threads > 0 &&
             n_blocks == 0)) {
            return false;
        }
    }
    return true;
}

void validate_or_rebuild_func_stages(const FuncNode &node, const TraceReport *trace,
                                     const Target &target, const HardwareProfile &hw,
                                     const HardwareModel &hw_model, const GrammarConfig &gtune,
                                     FuncScheduleSpec &spec,
                                     std::vector<ScopeEntry> &enclosing_prefix,
                                     std::vector<std::vector<ScopeEntry>> &out_scopes) {
    const int n_st = num_func_stages(node);
    const bool allow_sme =
        !hw_model.caps.is_gpu && hw_model.caps.find_unit("arm_sme2_streaming") != nullptr;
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
        erase_if(st.target_directives, [&](const TargetDirective &td) {
            return td.kind == TargetDirectiveKind::SMEStreaming &&
                   !is_legal_sme_var(st, td.var_name);
        });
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

bool is_valid_compute_with_pair(const FuncGraphInfo &dag, const ScheduleTree &tree,
                                const TraceReport *trace, int func_idx, const FuncScheduleSpec &sa,
                                const FuncBitSet &has_child_computed_at, int max_output_peers) {
    const FuncNode &na = dag.nodes[func_idx];
    const FuncNode *nb = dag.find_node(sa.compute_with_func);
    if (nb == nullptr || nb->topo_index == func_idx || nb->topo_index < 0 ||
        static_cast<size_t>(nb->topo_index) >= tree.funcs.size()) {
        return false;
    }
    const FuncScheduleSpec &sb = tree.funcs[nb->topo_index];
    if (!is_eligible_for_compute_with(na, sa, has_child_computed_at) ||
        !is_eligible_for_compute_with(*nb, sb, has_child_computed_at) ||
        na.is_output != nb->is_output ||
        (na.is_output && (max_output_peers < 2 || !compatible_output_domains(na, *nb))) ||
        has_directed_path(dag, func_idx, nb->topo_index) ||
        has_directed_path(dag, nb->topo_index, func_idx)) {
        return false;
    }

    FuncBitSet visited_chain(dag.nodes.size());
    visited_chain.set(func_idx);
    for (const FuncNode *cur = nb; cur != nullptr;) {
        if (visited_chain.test(cur->topo_index) || cur->topo_index < 0 ||
            static_cast<size_t>(cur->topo_index) >= tree.funcs.size()) {
            return false;
        }
        visited_chain.set(cur->topo_index);
        const std::string &next_name = tree.funcs[cur->topo_index].compute_with_func;
        cur = next_name.empty() ? nullptr : dag.find_node(next_name);
    }

    if (!share_compute_site(sa, sb) || sa.stages.size() != 1 || sb.stages.size() != 1 ||
        sa.stages[0].sme_streaming_var() != sb.stages[0].sme_streaming_var()) {
        return false;
    }
    SimulatedStage sim_a = simulate_stage_loops(na, trace, sa.stages[0]);
    SimulatedStage sim_b = simulate_stage_loops(*nb, trace, sb.stages[0]);
    if (!sim_a.valid || !sim_b.valid) {
        return false;
    }
    auto find_var_pos = [&](const SimulatedStage &sim) -> int {
        for (int k = 0; k < static_cast<int>(sim.inner_to_outer.size()); ++k) {
            if (sim.inner_to_outer[k].var == sa.compute_with_var) {
                return k;
            }
        }
        return -1;
    };
    const int pos_a = find_var_pos(sim_a);
    const int pos_b = find_var_pos(sim_b);
    if (pos_a < 0 || pos_b < 0) {
        return false;
    }
    const int n_fused_a = static_cast<int>(sim_a.inner_to_outer.size()) - pos_a;
    const int n_fused_b = static_cast<int>(sim_b.inner_to_outer.size()) - pos_b;
    if (n_fused_a != n_fused_b || n_fused_a < 1) {
        return false;
    }
    for (int off = 0; off < n_fused_a; ++off) {
        if (!same_loop_shape(sim_a.inner_to_outer[pos_a + off],
                             sim_b.inner_to_outer[pos_b + off])) {
            return false;
        }
    }
    return true;
}

struct DirectiveCheckContext {
    const FuncGraphInfo &dag;
    const TraceReport *trace;
    const HardwareCapabilities &caps;
    const std::vector<std::vector<std::vector<ScopeEntry>>> &stage_scopes;
};

template<typename Pred>
bool scope_paths_contain(const std::vector<std::vector<ScopeEntry>> &paths, Pred pred) {
    for (const auto &path : paths) {
        if (std::any_of(path.begin(), path.end(), pred)) {
            return true;
        }
    }
    return false;
}

void repair_fold_storage_factor(const DirectiveCheckContext &ctx, ScheduleTree &tree,
                                int func_idx) {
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
        bool non_affine = false;
        detail::for_each_direct_consumer_id(ctx.dag, kn, [&](FuncId cid) {
            const FuncNode *cn = ctx.dag.node_at(cid);
            if (!cn || cn->topo_index > hnode->topo_index || non_affine) {
                return;
            }
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                const bool matches_kn = (ef.producer_idx != kInvalidFuncId) ?
                                            (ef.producer_idx == k) :
                                            (ef.producer_name == kn.name);
                if (!matches_kn) {
                    continue;
                }
                if (ef.is_downsample || (static_cast<size_t>(fold_dim) < ef.relation.dims.size() &&
                                         ef.relation.dims[fold_dim].kind != CoordKind::Affine)) {
                    non_affine = true;
                    return;
                }
            }
        });
        if (non_affine) {
            sa.fold_storage.reset();
            return;
        }
    }

    // Reverse-topological box propagation from `hnode` down to `func_idx`.
    std::vector<std::vector<int64_t>> box_of(ctx.dag.nodes.size());
    box_of[hnode->topo_index] = inner_fp->pure_box;
    for (int k = hnode->topo_index - 1; k >= func_idx; --k) {
        const FuncNode &kn = ctx.dag.nodes[k];
        std::vector<int64_t> req;
        detail::for_each_direct_consumer_id(ctx.dag, kn, [&](FuncId cid) {
            const FuncNode *cn = ctx.dag.node_at(cid);
            if (!cn || cn->topo_index <= k || box_of[cn->topo_index].empty()) {
                return;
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
        });
        if (!req.empty()) {
            box_of[k] = std::move(req);
        }
    }
    if (box_of[func_idx].size() <= static_cast<size_t>(fold_dim)) {
        sa.fold_storage.reset();
        return;
    }
    int64_t store_dim_extent = node.root_bounds[fold_dim].extent_est;
    if (!sa.store_at_func.empty() && !sa.store_at_var.empty() && sa.store_at_var != "__root") {
        if (const FuncNode *s_site = ctx.dag.find_node(sa.store_at_func);
            s_site != nullptr && s_site->topo_index >= 0 &&
            s_site->topo_index < static_cast<int>(tree.funcs.size())) {
            const std::vector<int64_t> s_req = required_producer_box_at(
                ctx.dag, ctx.trace, node, *s_site, tree.funcs[s_site->topo_index], sa.store_at_var);
            if (static_cast<size_t>(fold_dim) < s_req.size() && s_req[fold_dim] > 0) {
                store_dim_extent = s_req[fold_dim];
            }
        }
    }
    // Halide's `FoldStorage` requires `factor >= req_extent` (and `>= req_extent + 1` for async rings)
    // and only folds when the realized extent inside `store_at` exceeds `factor`.
    const int64_t min_factor =
        box_of[func_idx][fold_dim] + (sa.async_producer ? int64_t{1} : int64_t{0});
    if (sa.fold_storage->factor < min_factor) {
        int new_f = (std::max)(2, sa.fold_storage->factor);
        while (new_f < min_factor && new_f < 64) {
            new_f *= 2;
        }
        if (new_f >= min_factor && store_dim_extent > static_cast<int64_t>(new_f) &&
            node.root_bounds[fold_dim].extent_est > static_cast<int64_t>(new_f) * 2) {
            sa.fold_storage->factor = new_f;
        } else {
            sa.fold_storage.reset();
        }
    } else if (store_dim_extent <= static_cast<int64_t>(sa.fold_storage->factor)) {
        sa.fold_storage.reset();
    }
}

// Returns true if `.async()` on Func `func_idx` meets Halide's `AsyncProducers` requirements: a
// CPU-threaded target, a forward-folded (factor >= 2) `StoreAtComputeAt` ring without hoisting or
// parallel loops, a single-stage single-valued Func, and no realized upstream producer nested
// between `store_at` and `compute_at` (`bad_producer_nesting_error`).
bool is_async_producer_legal(const DirectiveCheckContext &ctx, const ScheduleTree &tree,
                             int func_idx) {
    const FuncScheduleSpec &sa = tree.funcs[func_idx];
    const FuncNode &node = ctx.dag.nodes[func_idx];
    if (ctx.caps.is_gpu || !ctx.caps.supports_cpu_threads || sa.hoist_storage ||
        sa.placement != PlacementKind::StoreAtComputeAt || !sa.fold_storage.has_value() ||
        sa.fold_storage->factor < 2 || !sa.fold_storage->fold_forward || is_extern_func(node) ||
        node.num_tuple_elements != 1 || num_func_stages(node) != 1) {
        return false;
    }
    for (const StageScheduleSpec &st : sa.stages) {
        for (const LoopBinding &lb : st.bindings) {
            if (lb.annotation == LoopAnnotation::Parallel) {
                return false;
            }
        }
    }
    detail::SmallFuncIdStack p_stack;
    FuncBitSet seen_up(ctx.dag.nodes.size());
    p_stack.push_back(static_cast<FuncId>(func_idx));
    bool legal = true;
    while (!p_stack.empty() && legal) {
        const FuncId cur = p_stack.pop_back();
        const FuncNode *cur_n = ctx.dag.node_at(cur);
        if (cur_n == nullptr) {
            continue;
        }
        detail::for_each_direct_producer_id(ctx.dag, *cur_n, [&](FuncId pid) {
            if (!legal || seen_up.test(pid)) {
                return;
            }
            seen_up.set(pid);
            const FuncScheduleSpec &up_sp = tree.funcs[pid];
            if (up_sp.placement == PlacementKind::ComputeInline) {
                p_stack.push_back(pid);
            } else if (up_sp.placement != PlacementKind::ComputeRoot &&
                       !(up_sp.async_producer &&
                         up_sp.placement == PlacementKind::StoreAtComputeAt &&
                         up_sp.store_at_func == sa.store_at_func &&
                         up_sp.store_at_var == sa.store_at_var)) {
                legal = false;
            }
        });
    }
    return legal;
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
        erase_if(st.prefetches, [&](const PrefetchSpec &pf) {
            const FuncNode *tn = ctx.dag.find_node(pf.target_func);
            if (!tn || is_extern_func(*tn) || pf.offset < 1 ||
                tree.funcs[tn->topo_index].placement != PlacementKind::ComputeRoot) {
                return true;
            }
            bool has_at = false;
            bool has_from = false;
            for (const SimulatedLoop &sl : sim.inner_to_outer) {
                has_at |= (sl.var == pf.at_var);
                has_from |= (sl.var == pf.from_var);
            }
            return !(has_at && has_from);
        });
    }
}

// Drops `.specialize()`, parameter guards, and stage specializations on Func `func_idx` when it
// participates in `compute_with`, when any Func in `tree` is `.async()`, or on DAGs with > 3 subgraphs.
void suppress_unsafe_specializations(const DirectiveCheckContext &ctx, ScheduleTree &tree,
                                     int func_idx, bool any_async,
                                     const FuncBitSet &cw_target_mask) {
    FuncScheduleSpec &sa = tree.funcs[func_idx];
    if (sa.stage_specializations.empty()) {
        return;
    }
    const bool in_compute_with = !sa.compute_with_func.empty() || cw_target_mask.test(func_idx);
    if (in_compute_with || ctx.dag.subgraphs.size() > 3 || any_async) {
        sa.stage_specializations.clear();
    }
}

bool reads_boundary_clamp_inline(const FuncGraphInfo &dag, const ScheduleTree &tree, int func_idx) {
    if (func_idx < 0 || static_cast<size_t>(func_idx) >= dag.nodes.size()) {
        return false;
    }
    if (dag.nodes[func_idx].has_boundary_clamp_select) {
        return true;
    }
    detail::SmallFuncIdStack stack;
    FuncBitSet seen(dag.nodes.size());
    seen.set(func_idx);
    stack.push_back(static_cast<FuncId>(func_idx));
    bool found = false;
    while (!stack.empty() && !found) {
        const FuncId cur = stack.pop_back();
        const FuncNode *cur_n = dag.node_at(cur);
        if (cur_n == nullptr) {
            continue;
        }
        detail::for_each_direct_producer_id(dag, *cur_n, [&](FuncId pid) {
            if (found || seen.test(pid)) {
                return;
            }
            seen.set(pid);
            const FuncNode *pn = dag.node_at(pid);
            const FuncScheduleSpec *psp = tree.spec_at(pid);
            if (pn != nullptr && psp != nullptr && psp->placement == PlacementKind::ComputeInline) {
                if (pn->has_boundary_clamp_select) {
                    found = true;
                    return;
                }
                stack.push_back(pid);
            }
        });
    }
    return found;
}

void promote_clamped_update_simd_partitions(const FuncGraphInfo &dag, ScheduleTree &tree,
                                            const HardwareCapabilities &caps,
                                            const GrammarConfig &gtune,
                                            const FuncBitSet *active_mask = nullptr) {
    if (caps.is_gpu || !is_directive_allowed(gtune, ScheduleDirective::Partition)) {
        return;
    }
    for (size_t i = 0; i < tree.funcs.size() && i < dag.nodes.size(); ++i) {
        if (!is_func_active(active_mask, static_cast<int>(i))) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        if (is_extern_func(node) || spec.placement == PlacementKind::ComputeInline ||
            spec.has_lock(ScheduleLock::Stages) || spec.never_partition_all ||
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
bool is_valid_anchor_scope(const DirectiveCheckContext &ctx, const ScheduleTree &tree,
                           const std::string &anc_name, const std::string &at_var,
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
            if (se.func_name == anc_n->name && se.var_name == at_var && seen_outer &&
                !seen_inner_vec_or_thread) {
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
bool anchor_reading_stages_contain(const DirectiveCheckContext &ctx, const FuncNode &anchor_node,
                                   const std::string &producer_name, const std::string &eff_anchor,
                                   const std::string &var_name) {
    if (var_name.empty()) {
        return true;
    }
    const auto &scopes = ctx.stage_scopes[anchor_node.topo_index];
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
        return std::all_of(read_stages.begin(), read_stages.end(),
                           [&](int st) { return path_has_var(scopes[st]); });
    }
    return std::all_of(scopes.begin(), scopes.end(), path_has_var);
}

bool realized_consumer_in_anchor(const DirectiveCheckContext &ctx, const FuncNode &rn,
                                 const std::string &reader_prod_name, const std::string &eff_anchor,
                                 const StagingSpec &vn) {
    if (eff_anchor == rn.name) {
        return anchor_reading_stages_contain(ctx, rn, reader_prod_name, eff_anchor,
                                             vn.compute_at_var) &&
               anchor_reading_stages_contain(ctx, rn, reader_prod_name, eff_anchor,
                                             vn.store_at_var);
    }
    return scope_paths_contain(ctx.stage_scopes[rn.topo_index], [&](const ScopeEntry &se) {
        return se.func_name == eff_anchor && se.var_name == vn.compute_at_var;
    });
}

bool consumers_nested_in_anchor(const DirectiveCheckContext &ctx, const ScheduleTree &tree,
                                int func_idx, const StagingSpec &vn, const std::string &eff_anchor,
                                const FuncNode **single_cons) {
    const std::string &prod_name = ctx.dag.nodes[func_idx].name;
    auto check_consumer = [&](const FuncNode *cn_node) -> bool {
        if (!cn_node || cn_node->topo_index == func_idx || is_extern_func(*cn_node) ||
            tree.funcs[cn_node->topo_index].placement == PlacementKind::ComputeInline ||
            !realized_consumer_in_anchor(ctx, *cn_node, prod_name, eff_anchor, vn)) {
            return false;
        }
        *single_cons = cn_node;
        return true;
    };
    if (!vn.consumer_funcs.empty()) {
        return std::all_of(
            vn.consumer_funcs.begin(), vn.consumer_funcs.end(),
            [&](const std::string &cn) { return check_consumer(ctx.dag.find_node(cn)); });
    }
    const auto read_sites = collect_effective_read_sites(ctx.dag, tree, func_idx);
    return std::all_of(read_sites.begin(), read_sites.end(), [&](const auto &site) {
        return site.first >= 0 && static_cast<size_t>(site.first) < ctx.dag.nodes.size() &&
               check_consumer(&ctx.dag.nodes[site.first]);
    });
}

bool has_register_staging_scope(const DirectiveCheckContext &ctx, const ScheduleTree &tree,
                                const StagingSpec &vn, const std::string &eff_anchor,
                                const FuncNode *single_cons) {
    if (single_cons && vn.consumer_funcs.size() == 1) {
        return scope_paths_contain(
            ctx.stage_scopes[single_cons->topo_index], [&](const ScopeEntry &se) {
                return (se.func_name == single_cons->name || se.func_name == eff_anchor) &&
                       se.var_name == vn.reg_compute_at_var;
            });
    }
    return vn.consumer_funcs.empty() &&
           is_valid_anchor_scope(ctx, tree, eff_anchor, vn.reg_compute_at_var, true);
}

void downgrade_misaligned_async_copy(const DirectiveCheckContext &ctx, const ScheduleTree &tree,
                                     int func_idx, const std::string &eff_anchor, StagingSpec &vn) {
    if (vn.memory_type != MemoryType::GPUSharedAsync) {
        return;
    }
    const FuncNode &node = ctx.dag.nodes[func_idx];
    const PlacementKind pl = tree.funcs[func_idx].placement;
    const bool valid_global_source =
        (pl == PlacementKind::ComputeRoot) ||
        (node.is_wrapper && node.producers.empty() && node.stages.size() == 1 &&
         node.stages[0].algebra.branch_folding.is_identity_image_wrapper);
    if (!valid_global_source || node.num_tuple_elements != 1 || node.has_boundary_clamp_select ||
        is_extern_func(node)) {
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
            ctx.dag, ctx.trace, node, *anc_n, tree.funcs[anc_n->topo_index], vn.compute_at_var);
        if (!required.empty()) {
            req_ext0 = required[0];
        }
    }
    const int64_t need0 =
        static_cast<int64_t>((std::max)(2, vn.bx)) * static_cast<int64_t>(vn.vec_lanes);
    if (req_ext0 > 0 && (req_ext0 < need0 || (req_ext0 % need0) != 0)) {
        vn.memory_type = MemoryType::GPUShared;
    }
}

bool validate_compute_with_peer(const DirectiveCheckContext &ctx, const ScheduleTree &tree,
                                int func_idx, const std::string &eff_anchor,
                                const StagingSpec &vn) {
    const FuncNode &node = ctx.dag.nodes[func_idx];
    const FuncNode *peer_n = ctx.dag.find_node(vn.compute_with_peer_func);
    if (!peer_n || peer_n->topo_index < 0 || peer_n->topo_index >= func_idx || !ctx.caps.is_gpu ||
        node.root_bounds.size() < 2 || peer_n->root_bounds.size() != node.root_bounds.size() ||
        vn.stage_loads_in_registers || vn.consumer_funcs.size() != 1) {
        return false;
    }
    return std::any_of(tree.funcs[peer_n->topo_index].stagings.begin(),
                       tree.funcs[peer_n->topo_index].stagings.end(), [&](const StagingSpec &psi) {
                           return psi.kind == StagingKind::WrapEdge &&
                                  !psi.stage_loads_in_registers &&
                                  psi.compute_with_peer_func.empty() &&
                                  psi.consumer_funcs == vn.consumer_funcs &&
                                  psi.effective_anchor_func() == eff_anchor &&
                                  psi.compute_at_var == vn.compute_at_var && psi.bx == vn.bx &&
                                  psi.by == vn.by && ((psi.vec_lanes >= 2) == (vn.vec_lanes >= 2));
                       });
}

bool producer_encloses_wrapper(const DirectiveCheckContext &ctx, const ScheduleTree &tree,
                               int func_idx, const StagingSpec &vn, const std::string &eff_anchor) {
    const FuncScheduleSpec &ps = tree.funcs[func_idx];
    if (ps.placement == PlacementKind::ComputeRoot ||
        ps.placement == PlacementKind::ComputeInline) {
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

bool sanitize_wrap_edge(const DirectiveCheckContext &ctx, const ScheduleTree &tree, int func_idx,
                        const std::string &eff_anchor, StagingSpec &vn) {
    if (is_extern_func(ctx.dag.nodes[func_idx]) ||
        !producer_encloses_wrapper(ctx, tree, func_idx, vn, eff_anchor)) {
        return false;
    }
    const FuncScheduleSpec &ps = tree.funcs[func_idx];
    if (!ctx.caps.is_gpu && ps.placement == PlacementKind::ComputeAt &&
        ps.compute_at_func == eff_anchor && ps.compute_at_var == vn.compute_at_var &&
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

bool sanitize_virtual_node(const DirectiveCheckContext &ctx, const ScheduleTree &tree, int func_idx,
                           StagingSpec &vn) {
    if (vn.kind == StagingKind::SelfWrapRoot) {
        if (vn.memory_type == MemoryType::Tile && !vn.anchor_func.empty() &&
            !vn.compute_at_var.empty()) {
            const FuncScheduleSpec &fspec = tree.funcs[func_idx];
            auto stage_has_outer_var = [](const StageScheduleSpec &st, const char *vname) {
                return std::any_of(st.splits.begin(), st.splits.end(),
                                   [vname](const SplitDirective &sp) {
                                       return sp.outer_var == vname;
                                   });
            };
            const StageScheduleSpec *st0 = find_stage_spec(fspec, 0);
            const StageScheduleSpec *st1 = find_stage_spec(fspec, 1);
            const bool stages_match_mma =
                st0 != nullptr && stage_has_outer_var(*st0, "pg_rxo") &&
                stage_has_outer_var(*st0, "pg_ryo") &&
                (st1 == nullptr ||
                 (stage_has_outer_var(*st1, "pg_uxo") && stage_has_outer_var(*st1, "pg_uyo")));
            return !ctx.dag.nodes[func_idx].is_output && stages_match_mma &&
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
            return vn.align_modulus > 0 || vn.memory_type != MemoryType::Auto ||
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
    std::function<bool(StagingSpec &, const std::string &)> sanitize_nested =
        [&](StagingSpec &child, const std::string &parent_anchor) -> bool {
        if (child.kind != StagingKind::WrapEdge) {
            return false;
        }
        const std::string child_anchor =
            !child.effective_anchor_func().empty() ? child.effective_anchor_func() : parent_anchor;
        const bool child_allow_thread =
            (child.memory_type == MemoryType::Register || child.memory_type == MemoryType::Stack);
        if (child_anchor.empty() || child.compute_at_var.empty() ||
            !is_valid_anchor_scope(ctx, tree, child_anchor, child.compute_at_var, child_allow_thread) ||
            (!child.store_at_var.empty() &&
             !is_valid_anchor_scope(ctx, tree, child_anchor, child.store_at_var, child_allow_thread))) {
            return false;
        }
        erase_if(child.nested_stagings, [&](StagingSpec &grandchild) {
            return !sanitize_nested(grandchild, child_anchor);
        });
        return true;
    };

    if (vn.kind == StagingKind::WrapEdge) {
        if (!sanitize_wrap_edge(ctx, tree, func_idx, eff_anchor, vn)) {
            return false;
        }
        erase_if(vn.nested_stagings, [&](StagingSpec &child) {
            return !sanitize_nested(child, eff_anchor);
        });
        return true;
    }
    if (vn.kind == StagingKind::SplitCone) {
        if (vn.consumer_funcs.empty()) {
            return false;
        }
        const std::string &prod_name = ctx.dag.nodes[func_idx].name;
        const bool ok = std::all_of(
            vn.consumer_funcs.begin(), vn.consumer_funcs.end(), [&](const std::string &cn) {
                const FuncNode *cn_node = ctx.dag.find_node(cn);
                if (!cn_node || cn_node->topo_index == func_idx || is_extern_func(*cn_node)) {
                    return false;
                }
                if (tree.funcs[cn_node->topo_index].placement != PlacementKind::ComputeInline) {
                    return realized_consumer_in_anchor(ctx, *cn_node, prod_name, eff_anchor, vn);
                }
                const auto sites = collect_effective_read_sites(ctx.dag, tree, cn_node->topo_index);
                return !sites.empty() &&
                       std::all_of(sites.begin(), sites.end(), [&](const auto &site) {
                           return site.first >= 0 &&
                                  static_cast<size_t>(site.first) < ctx.dag.nodes.size() &&
                                  realized_consumer_in_anchor(ctx, ctx.dag.nodes[site.first],
                                                              cn_node->name, eff_anchor, vn);
                       });
            });
        if (!ok) {
            return false;
        }
        erase_if(vn.nested_stagings, [&](StagingSpec &child) {
            return !sanitize_nested(child, eff_anchor);
        });
        return true;
    }
    return true;
}

}  // namespace

void try_apply_sibling_compute_with(ScheduleTree &tree, const FuncGraphInfo &dag,
                                    const TraceReport *trace, const Subgraph &sg) {
    try_apply_sibling_compute_with(tree, dag, trace, sg,
                                   TacticsConfig{}.max_output_compute_with_peers);
}

void try_apply_sibling_compute_with(ScheduleTree &tree, const FuncGraphInfo &dag,
                                    const TraceReport *trace, const Subgraph &sg,
                                    int max_output_peers) {
    const FuncBitSet has_child_computed_at = compute_attached_host_mask(dag, tree);
    FuncBitSet already_paired(dag.nodes.size());
    for (size_t i = 0; i < sg.func_indices.size(); ++i) {
        const int idx_a = sg.func_indices[i];
        if (already_paired.test(idx_a) || idx_a < 0 ||
            static_cast<size_t>(idx_a) >= dag.nodes.size() ||
            static_cast<size_t>(idx_a) >= tree.funcs.size()) {
            continue;
        }
        const FuncNode &na = dag.nodes[idx_a];
        const FuncScheduleSpec &sa = tree.funcs[idx_a];
        if (!sa.compute_with_func.empty() ||
            !is_eligible_for_compute_with(na, sa, has_child_computed_at) ||
            (na.is_output && max_output_peers < 2)) {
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
            if (already_paired.test(idx_b) || idx_b < 0 ||
                static_cast<size_t>(idx_b) >= dag.nodes.size() ||
                static_cast<size_t>(idx_b) >= tree.funcs.size()) {
                continue;
            }
            const FuncNode &nb = dag.nodes[idx_b];
            const FuncScheduleSpec &sb = tree.funcs[idx_b];
            if (na.is_output != nb.is_output || !sb.compute_with_func.empty() ||
                !is_eligible_for_compute_with(nb, sb, has_child_computed_at) ||
                (na.is_output && !compatible_output_domains(na, nb)) ||
                !share_compute_site(sa, sb)) {
                continue;
            }
            const bool dep_conflict = std::any_of(group.begin(), group.end(), [&](int gm) {
                return has_directed_path(dag, gm, idx_b) || has_directed_path(dag, idx_b, gm);
            });
            if (dep_conflict) {
                continue;
            }
            if (!share_upstream_producer(dag, idx_a, idx_b) &&
                !(na.is_output && nb.is_output && na.producers.empty() && nb.producers.empty() &&
                  !dag.inferred_args.empty())) {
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
                if (sites_a != sites_b && (sa.placement != PlacementKind::ComputeAt ||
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
                    if (sim_a.inner_to_outer[k].total_extent_est !=
                        sim_b.inner_to_outer[k].total_extent_est) {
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
                already_paired.set(gm);
            }
        }
    }
}

FuncScheduleSpec build_safe_root_func_spec(const FuncNode &node, const TraceReport *trace,
                                           const Target &target, const HardwareProfile &hw,
                                           const GrammarConfig &gtune) {
    FuncScheduleSpec spec;
    spec.func_index = node.topo_index;
    spec.func_name = node.name;
    if (is_extern_func(node)) {
        return spec;
    }

    TuningConfig model_tuning;
    model_tuning.grammar = gtune;
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, model_tuning);
    ScopeTilePlan base_plan = ScopeTilePlan::for_hierarchy(hw_model.hierarchy);
    base_plan.lattice_level = FusionDepth::AllRoot;
    base_plan.allow_inline = false;

    apply_stage_schedules(spec, node, trace, target, hw_model, base_plan, gtune);
    const HardwareCapabilities target_caps = HardwareCapabilities::from_target(target);
    if (is_host_only_gpu_func(node, target_caps)) {
        sanitize_host_only_gpu_func(node, trace, target_caps, spec);
    }
    return spec;
}

namespace {

struct DirectiveFilter {
    const FuncGraphInfo &dag;
    uint64_t mask = 0;
    const std::vector<std::set<std::string>> &removed_vars;

    bool allow(ScheduleDirective d) const {
        return (mask & directive_bit(d)) != 0;
    }
    bool var_removed(const std::string &fn, const std::string &var) const {
        if (fn.empty() || var.empty()) {
            return false;
        }
        const FuncId fid = dag.find_node_index(fn);
        return fid != kInvalidFuncId && static_cast<size_t>(fid) < removed_vars.size() &&
               removed_vars[fid].count(var) > 0;
    }
    bool store_disallowed(const std::string &fn, const std::string &var) const {
        return (var == "__root" && !allow(ScheduleDirective::StoreRoot)) ||
               (var != "__root" && !allow(ScheduleDirective::StoreAt)) || var_removed(fn, var);
    }
    void filter_bounds(std::vector<BoundExtentSpec> &bes) const {
        erase_if(bes, [&](const BoundExtentSpec &be) { return !allow(directive_for(be)); });
    }
};

void strip_disallowed_stage_directives(StageScheduleSpec &st, uint64_t mask,
                                       std::set<std::string> &removed) {
    const auto allow = [mask](ScheduleDirective d) { return (mask & directive_bit(d)) != 0; };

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
        erase_if(st.fuses, [&](const FuseDirective &fu) {
            if (removed.count(fu.var1) > 0 || removed.count(fu.var2) > 0) {
                removed.insert(fu.fused_var);
                return true;
            }
            return false;
        });
    }

    if (!allow(ScheduleDirective::Reorder)) {
        st.reorder_vars.clear();
    } else if (!removed.empty()) {
        erase_if(st.reorder_vars, [&](const std::string &v) { return removed.count(v) > 0; });
    }

    for (LoopBinding &b : st.bindings) {
        if (const std::optional<ScheduleDirective> dir = directive_for(b.annotation);
            dir.has_value() && !allow(*dir)) {
            b.annotation = LoopAnnotation::Serial;
        }
        if (!allow(ScheduleDirective::Partition)) {
            b.partition = Partition::Auto;
        }
    }
    erase_if(st.bindings, [&](const LoopBinding &b) {
        return removed.count(b.var) > 0 ||
               (b.annotation == LoopAnnotation::Serial && b.partition == Partition::Auto);
    });

    if (!allow(ScheduleDirective::Prefetch)) {
        st.prefetches.clear();
    } else if (!removed.empty()) {
        erase_if(st.prefetches, [&](const PrefetchSpec &pf) {
            return removed.count(pf.at_var) > 0 || removed.count(pf.from_var) > 0;
        });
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

    const TargetDirectiveRegistry &dir_reg = TargetDirectiveRegistry::instance();
    erase_if(st.target_directives, [&](const TargetDirective &td) {
        return !dir_reg.is_allowed(td, mask) ||
               (!td.var_name.empty() && removed.count(td.var_name) > 0);
    });
}

void strip_disallowed_staging_directives(const DirectiveFilter &flt, FuncScheduleSpec &sa) {
    if (sa.stagings.empty()) {
        return;
    }
    std::vector<StagingSpec> kept_vn;
    for (StagingSpec vn : sa.stagings) {
        if (!flt.allow(directive_for(vn.kind))) {
            continue;
        }
        const std::string eff_anc = vn.effective_anchor_func();
        if (vn.kind == StagingKind::FactorReduction) {
            if (!vn.anchor_func.empty() && (!flt.allow(ScheduleDirective::ComputeAt) ||
                                            flt.var_removed(eff_anc, vn.compute_at_var))) {
                continue;
            }
            if (!flt.allow(ScheduleDirective::GPUBlocks) ||
                !flt.allow(ScheduleDirective::GPUThreads)) {
                vn.bx = 0;
            }
        } else if (vn.kind != StagingKind::SelfWrapRoot &&
                   (!flt.allow(ScheduleDirective::ComputeAt) ||
                    flt.var_removed(eff_anc, vn.compute_at_var))) {
            continue;
        }
        if (vn.kind == StagingKind::SelfWrapRoot && !flt.allow(ScheduleDirective::ComputeAt) &&
            !vn.compute_at_var.empty()) {
            continue;
        }
        if (!vn.store_at_var.empty() && flt.store_disallowed(eff_anc, vn.store_at_var)) {
            vn.store_at_var.clear();
        }
        if (!flt.allow(ScheduleDirective::StoreIn)) {
            vn.memory_type = MemoryType::Auto;
        }
        if (!flt.allow(ScheduleDirective::HoistStorage)) {
            vn.hoist_storage = false;
        }
        if (!flt.allow(ScheduleDirective::AlignStorage)) {
            vn.align_modulus = 0;
        }
        if (!flt.allow(ScheduleDirective::ComputeWith)) {
            vn.compute_with_peer_func.clear();
        }
        if (!flt.allow(ScheduleDirective::Vectorize) || !flt.allow(ScheduleDirective::Split)) {
            vn.vec_lanes = 1;
            vn.reg_vec_lanes = 1;
        }
        if (!flt.allow(ScheduleDirective::Split) || !flt.allow(ScheduleDirective::GPUThreads)) {
            vn.bx = 0;
            vn.by = 0;
        }
        if (!flt.allow(ScheduleDirective::Split) || !flt.allow(ScheduleDirective::Unroll)) {
            vn.unroll_outer = 1;
            vn.reg_unroll_x = 1;
            vn.reg_unroll_y = 1;
        }
        if (!flt.allow(ScheduleDirective::Split)) {
            vn.scatter_dim = -1;
            vn.scatter_x_tile = 1;
        }
        if (!flt.allow(ScheduleDirective::In)) {
            vn.stage_loads_in_registers = false;
            vn.nested_stagings.clear();
        }
        for (StageScheduleSpec &wst : vn.wrapper_stages) {
            std::set<std::string> wrapper_removed;
            strip_disallowed_stage_directives(wst, flt.mask, wrapper_removed);
        }
        if (!vn.nested_stagings.empty()) {
            FuncScheduleSpec tmp_nested;
            tmp_nested.stagings = std::move(vn.nested_stagings);
            strip_disallowed_staging_directives(flt, tmp_nested);
            vn.nested_stagings = std::move(tmp_nested.stagings);
        }
        flt.filter_bounds(vn.bound_extents);
        kept_vn.push_back(std::move(vn));
    }
    sa.stagings = std::move(kept_vn);
}

void strip_disallowed_func_directives(const DirectiveFilter &flt, const FuncNode &node,
                                      FuncScheduleSpec &sa, const FuncBitSet &anchored_mask) {
    if (!flt.allow(ScheduleDirective::StoreIn)) {
        sa.memory_type = MemoryType::Auto;
    }
    if (!flt.allow(ScheduleDirective::ReorderStorage)) {
        sa.storage_order.clear();
    }
    if (!flt.allow(ScheduleDirective::AlignStorage)) {
        sa.align_dim_var.clear();
        sa.align_modulus = 0;
    }
    flt.filter_bounds(sa.bound_extents);
    if (!flt.allow(ScheduleDirective::FoldStorage)) {
        sa.fold_storage.reset();
    }
    if (!flt.allow(ScheduleDirective::HoistStorage)) {
        sa.hoist_storage = false;
    }
    const TargetDirectiveRegistry &dir_reg = TargetDirectiveRegistry::instance();
    erase_if(sa.target_directives,
             [&](const TargetDirective &td) { return !dir_reg.is_allowed(td, flt.mask); });
    if (!flt.allow(ScheduleDirective::Async)) {
        sa.async_producer = false;
    }
    if (!flt.allow(ScheduleDirective::Specialize)) {
        sa.stage_specializations.clear();
    } else {
        for (StageSpecialization &ss : sa.stage_specializations) {
            if (ss.stage_override.has_value()) {
                std::set<std::string> spec_removed;
                strip_disallowed_stage_directives(*ss.stage_override, flt.mask, spec_removed);
            }
        }
    }
    if (!flt.allow(ScheduleDirective::NeverPartitionAll)) {
        sa.never_partition_all = false;
    }
    if (!flt.allow(ScheduleDirective::ComputeWith) ||
        flt.var_removed(sa.compute_with_func, sa.compute_with_var)) {
        clear_compute_with_spec(sa);
    }

    strip_disallowed_staging_directives(flt, sa);

    if (sa.placement == PlacementKind::StoreAtComputeAt &&
        flt.store_disallowed(sa.store_at_func, sa.store_at_var)) {
        sa.placement = PlacementKind::ComputeAt;
        sa.store_at_func.clear();
        sa.store_at_var.clear();
        sa.fold_storage.reset();
        sa.hoist_storage = false;
    }
    if (is_nested_placement(sa) && (!flt.allow(ScheduleDirective::ComputeAt) ||
                                    flt.var_removed(sa.compute_at_func, sa.compute_at_var))) {
        sa.placement = PlacementKind::ComputeRoot;
        sa.clear_anchors();
        sa.fold_storage.reset();
        sa.hoist_storage = false;
        if (sa.memory_type == MemoryType::Stack ||
            (is_gpu_device_mem(sa.memory_type) && sa.memory_type != MemoryType::Tile)) {
            sa.memory_type = MemoryType::Auto;
        }
    }
    if (sa.placement == PlacementKind::ComputeInline &&
        !flt.allow(ScheduleDirective::ComputeInline)) {
        sa.placement = PlacementKind::ComputeRoot;
    }
    if (sa.placement == PlacementKind::ComputeRoot && !flt.allow(ScheduleDirective::ComputeRoot) &&
        !node.is_output && !is_extern_func(node) && can_inline_func(node) &&
        flt.allow(ScheduleDirective::ComputeInline) && !anchored_mask.test(node.topo_index)) {
        sa.placement = PlacementKind::ComputeInline;
        sa.stages.clear();
        sa.stage_specializations.clear();
        sa.bound_extents.clear();
        clear_storage_directives(sa);
    }
}

void enforce_allowed_directives(ScheduleTree &tree, const FuncGraphInfo &dag,
                                const GrammarConfig &gtune) {
    if (is_all_directives_allowed(gtune)) {
        return;
    }
    const uint64_t mask = resolve_allowed_directives_mask(gtune.allowed_directives);
    const int n_funcs = static_cast<int>(dag.nodes.size());
    std::vector<std::set<std::string>> removed_vars(static_cast<size_t>(n_funcs));

    for (int i = 0; i < n_funcs; ++i) {
        for (StageScheduleSpec &st : tree.funcs[i].stages) {
            strip_disallowed_stage_directives(st, mask, removed_vars[i]);
        }
    }
    const DirectiveFilter flt{dag, mask, removed_vars};
    const FuncBitSet anchored_mask = compute_anchored_func_mask(dag, tree);
    for (int i = 0; i < n_funcs; ++i) {
        strip_disallowed_func_directives(flt, dag.nodes[i], tree.funcs[i], anchored_mask);
    }
}

template<typename Fn>
void for_each_referenced_func_name(const FuncScheduleSpec &sp, Fn &&fn) {
    fn(sp.compute_at_func);
    fn(sp.store_at_func);
    fn(sp.compute_with_func);
    for (const StagingSpec &vn : sp.stagings) {
        fn(vn.effective_anchor_func());
        fn(vn.compute_with_peer_func);
        for (const std::string &cn : vn.consumer_funcs) {
            fn(cn);
        }
    }
}

FuncBitSet build_dirty_legalize_closure(const FuncGraphInfo &dag, const ScheduleTree &tree,
                                        const std::set<std::string> &dirty_funcs) {
    const int n_funcs = static_cast<int>(dag.nodes.size());
    FuncBitSet active(static_cast<size_t>(n_funcs));
    FuncBitSet dirty_sgs(dag.subgraphs.size());
    auto mark_idx = [&](int idx) -> bool {
        if (idx >= 0 && idx < n_funcs && !active.test(idx)) {
            active.set(idx);
            return true;
        }
        return false;
    };
    auto mark_name = [&](const std::string &nm) -> bool {
        if (!nm.empty()) {
            if (const FuncId id = dag.find_node_index(nm); id != kInvalidFuncId) {
                return mark_idx(id);
            }
        }
        return false;
    };

    for (const std::string &fn : dirty_funcs) {
        const FuncId id = dag.find_node_index(fn);
        if (const FuncNode *node = dag.node_at(id)) {
            mark_idx(id);
            if (node->subgraph_id >= 0) {
                dirty_sgs.set(node->subgraph_id);
            }
        }
    }
    dirty_sgs.for_each([&](FuncId sg_id) {
        if (sg_id >= 0 && static_cast<size_t>(sg_id) < dag.subgraphs.size()) {
            for (int idx : dag.subgraphs[sg_id].func_indices) {
                mark_idx(idx);
            }
        }
    });

    const FuncBitSet seed_active = active;
    seed_active.for_each([&](FuncId id) {
        if (const FuncNode *fn = dag.node_at(id)) {
            detail::for_each_direct_producer_id(dag, *fn, [&](FuncId pid) { mark_idx(pid); });
            detail::for_each_direct_consumer_id(dag, *fn, [&](FuncId cid) { mark_idx(cid); });
        }
    });

    bool changed = true;
    while (changed) {
        changed = false;
        for (int i = 0; i < n_funcs; ++i) {
            const FuncScheduleSpec &sp = tree.funcs[i];
            if (active.test(i)) {
                for_each_referenced_func_name(
                    sp, [&](const std::string &nm) { changed |= mark_name(nm); });
                if (sp.placement == PlacementKind::ComputeInline) {
                    const FuncNode &fn = dag.nodes[i];
                    detail::for_each_direct_producer_id(
                        dag, fn, [&](FuncId pid) { changed |= mark_idx(pid); });
                    detail::for_each_direct_consumer_id(
                        dag, fn, [&](FuncId cid) { changed |= mark_idx(cid); });
                }
            } else {
                bool touches_active = false;
                for_each_referenced_func_name(sp, [&](const std::string &nm) {
                    if (!nm.empty() && !touches_active) {
                        const FuncId tid = dag.find_node_index(nm);
                        touches_active = (tid != kInvalidFuncId && active.test(tid));
                    }
                });
                if (touches_active) {
                    changed |= mark_idx(i);
                }
            }
        }
    }
    return active;
}

void pass_normalize_placements_and_storage(ScheduleTree &tree, const FuncGraphInfo &dag,
                                           const TraceReport *trace, const Target &target,
                                           const HardwareProfile &hw, const GrammarConfig &gtune,
                                           const FuncBitSet *active_mask) {
    const int n_funcs = static_cast<int>(dag.nodes.size());
    const bool allow_inline = is_directive_allowed(gtune, ScheduleDirective::ComputeInline);
    for (int i = 0; i < n_funcs; ++i) {
        if (!is_func_active(active_mask, i)) {
            continue;
        }
        if (!allow_inline && tree.funcs[i].placement == PlacementKind::ComputeInline) {
            tree.funcs[i].placement = PlacementKind::ComputeRoot;
        }
        normalize_func_placement_and_storage(i, dag.nodes[i], trace, target, hw, gtune,
                                             tree.funcs[i]);
    }
}

void
pass_verify_scopes_and_stages(ScheduleTree &tree, const FuncGraphInfo &dag,
                              const TraceReport *trace, const Target &target,
                              const HardwareProfile &hw, const HardwareModel &hw_model,
                              const GrammarConfig &gtune, const FuncBitSet *active_mask,
                              std::vector<std::vector<std::vector<ScopeEntry>>> &stage_scopes) {
    const int n_funcs = static_cast<int>(dag.nodes.size());
    stage_scopes.assign(static_cast<size_t>(n_funcs), {});
    FuncBitSet anchored_mask = compute_anchored_func_mask(dag, tree);
    bool anchors_mutated = false;

    for (int i = n_funcs - 1; i >= 0; --i) {
        if (!is_func_active(active_mask, i)) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        if (is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
            continue;
        }

        const bool had_anchor = !spec.compute_at_func.empty() || !spec.store_at_func.empty();
        std::vector<ScopeEntry> enclosing_prefix;
        if (!verify_lca_scope_and_sanitize_gpu_nesting(dag, tree, i, stage_scopes, target, spec,
                                                       enclosing_prefix)) {
            if (node.prefer_inline && anchors_mutated) {
                anchored_mask = compute_anchored_func_mask(dag, tree);
                anchors_mutated = false;
            }
            if (node.prefer_inline && !anchored_mask.test(i)) {
                spec.placement = PlacementKind::ComputeInline;
                normalize_func_placement_and_storage(i, node, trace, target, hw, gtune, spec);
                anchors_mutated |= had_anchor;
                continue;
            }
            spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
            enclosing_prefix.clear();
            anchors_mutated |= had_anchor;
        }

        if (spec.placement == PlacementKind::ComputeRoot && enclosing_prefix.empty()) {
            for (const StagingSpec &vn : spec.stagings) {
                if (vn.kind == StagingKind::SelfWrapRoot && vn.memory_type == MemoryType::Tile &&
                    !vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
                    const FuncId anc_id = dag.find_node_index(vn.anchor_func);
                    if (const FuncNode *anc_n = dag.node_at(anc_id);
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

        const PlacementKind pre_validate_pl = spec.placement;
        validate_or_rebuild_func_stages(node, trace, target, hw, hw_model, gtune, spec,
                                        enclosing_prefix, stage_scopes[i]);
        if (had_anchor && pre_validate_pl != spec.placement) {
            anchors_mutated = true;
        }
    }
}

void pass_sanitize_cross_func_directives(
    ScheduleTree &tree, const FuncGraphInfo &dag, const TraceReport *trace,
    const HardwareCapabilities &target_caps,
    const std::vector<std::vector<std::vector<ScopeEntry>>> &stage_scopes,
    const FuncBitSet *active_mask) {
    const int n_funcs = static_cast<int>(dag.nodes.size());
    const DirectiveCheckContext ctx{dag, trace, target_caps, stage_scopes};

    for (int i = 0; i < n_funcs; ++i) {
        if (!is_func_active(active_mask, i)) {
            continue;
        }
        repair_fold_storage_factor(ctx, tree, i);
        FuncScheduleSpec &sa = tree.funcs[i];
        if (sa.async_producer && !is_async_producer_legal(ctx, tree, i)) {
            sa.async_producer = false;
        }
    }

    bool any_async = false;
    FuncBitSet cw_target_mask(dag.nodes.size());
    for (const FuncScheduleSpec &f : tree.funcs) {
        any_async |= f.async_producer;
        if (!f.compute_with_func.empty()) {
            const FuncId cwid = dag.find_node_index(f.compute_with_func);
            if (cwid != kInvalidFuncId) {
                cw_target_mask.set(cwid);
            }
        }
    }

    for (int i = 0; i < n_funcs; ++i) {
        if (!is_func_active(active_mask, i)) {
            continue;
        }
        FuncScheduleSpec &sa = tree.funcs[i];
        prune_illegal_prefetches(ctx, tree, i);
        sanitize_stage_specializations(dag.nodes[i], trace, target_caps, sa);
        suppress_unsafe_specializations(ctx, tree, i, any_async, cw_target_mask);

        if (!sa.stagings.empty()) {
            erase_if(sa.stagings,
                     [&](StagingSpec &vn) { return !sanitize_virtual_node(ctx, tree, i, vn); });
        }
    }
}

void pass_validate_compute_with_groups(ScheduleTree &tree, const FuncGraphInfo &dag,
                                       const TraceReport *trace, int max_out_cw_peers,
                                       const FuncBitSet *active_mask) {
    const int n_funcs = static_cast<int>(dag.nodes.size());
    const FuncBitSet has_child_computed_at = compute_attached_host_mask(dag, tree);
    std::map<int, int> output_cw_peer_count;
    for (int i = 0; i < n_funcs; ++i) {
        if (!is_func_active(active_mask, i)) {
            continue;
        }
        FuncScheduleSpec &sa = tree.funcs[i];
        if (sa.compute_with_func.empty()) {
            continue;
        }
        bool valid = is_valid_compute_with_pair(dag, tree, trace, i, sa, has_child_computed_at,
                                                max_out_cw_peers);
        if (valid && dag.nodes[i].is_output) {
            const FuncNode *sink = dag.find_node(sa.compute_with_func);
            while (sink != nullptr && sink->topo_index >= 0 &&
                   static_cast<size_t>(sink->topo_index) < tree.funcs.size() &&
                   !tree.funcs[sink->topo_index].compute_with_func.empty()) {
                sink = dag.find_node(tree.funcs[sink->topo_index].compute_with_func);
            }
            const int sink_idx = sink != nullptr ? sink->topo_index : i;
            int &peers = output_cw_peer_count[sink_idx];
            if (peers == 0) {
                peers = 1;
            }
            if (peers + 1 > max_out_cw_peers) {
                valid = false;
            } else {
                ++peers;
            }
        }
        if (!valid) {
            clear_compute_with_spec(sa);
        }
    }
}

void pass_enforce_hardware_and_bounds_invariants(ScheduleTree &tree, const FuncGraphInfo &dag,
                                                 const TraceReport *trace, const Target &target,
                                                 const HardwareProfile &hw,
                                                 const HardwareModel &hw_model,
                                                 const HardwareCapabilities &target_caps,
                                                 const GrammarConfig &gtune,
                                                 const FuncBitSet *active_mask) {
    if (hw_model.caps.is_gpu) {
        sanitize_gpu_lane_extents(tree, dag, hw_model);
        sanitize_gpu_kernel_threadgroup_caps(tree, dag, trace, target, hw, hw_model, gtune);
    }
    sanitize_tile_memory_allocations(tree, dag, trace, target, hw, gtune);
    promote_clamped_update_simd_partitions(dag, tree, target_caps, gtune, active_mask);
    enforce_allowed_directives(tree, dag, gtune);
    if (!is_all_directives_allowed(gtune)) {
        const int n_funcs = static_cast<int>(dag.nodes.size());
        for (int i = 0; i < n_funcs; ++i) {
            sanitize_func_stage_bindings_and_splits(dag.nodes[i], trace, target_caps,
                                                    tree.funcs[i]);
            sanitize_stage_specializations(dag.nodes[i], trace, target_caps, tree.funcs[i]);
        }
    }
    drop_bounds_not_covering_compute_site(tree, dag, trace, active_mask);
}

}  // namespace

void legalize_schedule(ScheduleTree &tree, const FuncGraphInfo &dag, const TraceReport *trace,
                       const Target &target, const HardwareProfile &hw, const TuningConfig &tuning,
                       const std::set<std::string> *dirty_funcs) {
    const GrammarConfig &gtune = tuning.grammar;
    const int n_funcs = static_cast<int>(dag.nodes.size());
    tree.funcs.resize(static_cast<size_t>(n_funcs));
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    const HardwareCapabilities target_caps = HardwareCapabilities::from_target(target);

    const bool use_dirty_scope = dirty_funcs != nullptr && !dirty_funcs->empty() &&
                                 dag.subgraphs.size() > 1 && is_all_directives_allowed(gtune);
    FuncBitSet dirty_mask;
    if (use_dirty_scope) {
        dirty_mask = build_dirty_legalize_closure(dag, tree, *dirty_funcs);
    }
    const FuncBitSet *active_mask = use_dirty_scope ? &dirty_mask : nullptr;

    pass_normalize_placements_and_storage(tree, dag, trace, target, hw, gtune, active_mask);

    std::vector<std::vector<std::vector<ScopeEntry>>> stage_scopes;
    pass_verify_scopes_and_stages(tree, dag, trace, target, hw, hw_model, gtune, active_mask,
                                  stage_scopes);

    pass_sanitize_cross_func_directives(tree, dag, trace, target_caps, stage_scopes, active_mask);
    pass_validate_compute_with_groups(tree, dag, trace,
                                      tuning.tactics.max_output_compute_with_peers, active_mask);
    pass_enforce_hardware_and_bounds_invariants(tree, dag, trace, target, hw, hw_model, target_caps,
                                                gtune, active_mask);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
