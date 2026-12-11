#include "synthesis/Tactics.h"

#include "ASLog.h"
#include "analysis/Dataflow.h"
#include "schedule/State.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

void emit_local_move(std::vector<ScheduleMove> &out,
                     std::string tactic_name,
                     const std::string &target_func,
                     ScheduleTree cand,
                     int subgraph_id,
                     std::set<std::string> mutated_funcs) {
    emit_move(out, std::move(tactic_name), target_func, std::move(cand),
              subgraph_id, std::move(mutated_funcs), std::numeric_limits<double>::quiet_NaN());
}

void clear_compute_with_links(ScheduleTree &tree, const std::string &func_name) {
    for (FuncScheduleSpec &fs : tree.funcs) {
        if (fs.func_name == func_name || fs.compute_with_func == func_name) {
            fs.compute_with_func.clear();
            fs.compute_with_var.clear();
        }
    }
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
                         bool is_rvar = false) {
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

int min_downstream_split_factor(const StageScheduleSpec &st, const std::string &split_inner_var) {
    int min_f = 1;
    for (const SplitDirective &sp : st.splits) {
        if (sp.old_var == split_inner_var) {
            min_f = (std::max)(min_f, sp.factor);
        }
    }
    return min_f;
}

void classify_stage_loop_rvar(const FuncNode &node,
                              int stage_index,
                              const std::string &loop_var,
                              bool &is_rvar_out,
                              bool &is_sequential_rvar_out) {
    is_rvar_out = false;
    is_sequential_rvar_out = false;
    if (stage_index < 0 || stage_index >= static_cast<int>(node.stages.size())) {
        return;
    }
    const StageAnalysis &sa = node.stages[stage_index];
    for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
        const std::string &rname = sa.rvars[ri].var;
        if (loop_var == rname ||
            loop_var.rfind(rname + ".", 0) == 0 ||
            loop_var.rfind(rname + "_", 0) == 0) {
            is_rvar_out = true;
            if (sa.has_sequential_self_dep ||
                (ri < sa.rvar_is_associative.size() && !sa.rvar_is_associative[ri])) {
                is_sequential_rvar_out = true;
            }
        }
    }
}

double estimate_func_alu_per_byte(const FuncNode &node, const FuncProfileMetrics &metrics) {
    int64_t ops_per_pt = 1;
    for (const StageAnalysis &sa : node.stages) {
        ops_per_pt += sa.ops.total_alu_ops() + sa.ops.loads;
    }
    const double total_alu_est =
        static_cast<double>((std::max)(uint64_t{1}, metrics.points_computed)) *
        static_cast<double>(ops_per_pt);
    const double total_bytes_obs =
        static_cast<double>((std::max)(uint64_t{1}, metrics.bytes_loaded + metrics.bytes_stored));
    return total_alu_est / total_bytes_obs;
}

// -----------------------------------------------------------------------------
// 7. BottleneckRefinementTactic: CEGAR Repairs & Local Neighborhood Rewrites
// -----------------------------------------------------------------------------

// SIMD lanes for the first output type of `node` (4 when it has none). Phase 4 moves size vector
// splits from this rather than `natural_vector_lanes`, which looks at the widest output type.
int cegar_lanes(const FuncNode &node, const HardwareModel &hw_model) {
    return !node.output_types.empty() ? hw_model.raw_profile.simd.natural_lanes(node.output_types[0]) : 4;
}

// Splits `var` of `st` by `factor` and puts `(inner, outer)` where `var` was in the loop order.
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

void propose_gather_scatter_moves(const ScheduleTree &base_tree,
                                  const FuncNode &node,
                                  const FuncProfileMetrics &metrics,
                                  const HardwareModel &hw_model,
                                  std::vector<ScheduleMove> &out) {
    if (metrics.gathers + metrics.scatters == 0) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }
    if (node.stages.empty() || node.stages[0].pure_dims.size() < 2) {
        return;
    }

    if (!node.is_output && !node.is_extern && !node.is_structural_cut && node.root_bounds.size() >= 2) {
        ScheduleTree cand = base_tree;
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            const std::string &d0 = node.root_bounds[0].var;
            const bool currently_planar = fs->storage_order.empty() || fs->storage_order[0] == d0;
            fs->storage_order.clear();
            if (currently_planar) {
                if (node.root_bounds.size() >= 3) {
                    fs->storage_order.push_back(node.root_bounds[2].var);
                    fs->storage_order.push_back(node.root_bounds[0].var);
                    fs->storage_order.push_back(node.root_bounds[1].var);
                    for (size_t d = 3; d < node.root_bounds.size(); ++d) {
                        fs->storage_order.push_back(node.root_bounds[d].var);
                    }
                } else {
                    fs->storage_order.push_back(node.root_bounds[1].var);
                    fs->storage_order.push_back(node.root_bounds[0].var);
                }
                fs->align_dim_var = fs->storage_order[0];
            } else {
                fs->align_dim_var.clear();
                fs->align_modulus = 0;
            }
            emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
        }
    }

    const StageScheduleSpec &st0 = orig->stages[0];
    if (st0.stage_index != 0 || st0.reorder_vars.size() < 2) {
        return;
    }
    const std::string &v0 = st0.reorder_vars[0];
    const std::string &v1 = st0.reorder_vars[1];
    const LoopAnnotation a0 = get_loop_annotation(st0, v0);
    const LoopAnnotation a1 = get_loop_annotation(st0, v1);

    const bool safe_to_swap =
        a0 != LoopAnnotation::Parallel && a1 != LoopAnnotation::Parallel &&
        a0 != LoopAnnotation::GPUBlock && a1 != LoopAnnotation::GPUBlock &&
        !is_var_referenced_externally(base_tree, node.name, v0) &&
        !is_var_referenced_externally(base_tree, node.name, v1);
    if (!safe_to_swap) {
        return;
    }

    ScheduleTree cand = base_tree;
    FuncScheduleSpec *fs = cand.find_func(node.name);
    if (fs == nullptr) {
        return;
    }
    clear_compute_with_links(cand, node.name);
    std::swap(fs->stages[0].reorder_vars[0], fs->stages[0].reorder_vars[1]);

    if (a0 == LoopAnnotation::Vectorize && a1 == LoopAnnotation::Serial) {
        for (SplitDirective &sp : fs->stages[0].splits) {
            if (sp.inner_var == v1 && !sp.is_rvar) {
                sp.factor = (std::max)(sp.factor, cegar_lanes(node, hw_model));
                set_loop_annotation(fs->stages[0], v0, LoopAnnotation::Serial);
                set_loop_annotation(fs->stages[0], v1, LoopAnnotation::Vectorize);
                emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
                break;
            }
        }
    } else if (a0 != LoopAnnotation::Vectorize) {
        emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
    }
}

void propose_cegar_utilization_moves(const ScheduleTree &base_tree,
                                     const FuncNode &node,
                                     const FuncProfileMetrics &metrics,
                                     const HardwareModel &hw_model,
                                     const SearchConfig &stune,
                                     std::vector<ScheduleMove> &out) {
    if (node.is_extern || hw_model.caps.is_gpu) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement != PlacementKind::ComputeRoot || orig->stages.empty()) {
        return;
    }

    const HardwareProfile &hw = hw_model.raw_profile;
    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    if (eff_threads <= 1) {
        return;
    }

    const double eta = metrics.avg_active_threads > 0.0 ?
                           (metrics.avg_active_threads / static_cast<double>(eff_threads)) :
                           1.0;
    const bool underutilized = (eta < stune.cegar_low_utilization_ratio) ||
                               (metrics.parallel_tasks > 0 &&
                                static_cast<int>(metrics.parallel_tasks) < 2 * eff_threads);
    if (!underutilized) {
        return;
    }

    const StageScheduleSpec &st0 = orig->stages[0];
    if (st0.fuses.empty() && st0.reorder_vars.size() >= 3) {
        const std::string &v_inner = st0.reorder_vars[st0.reorder_vars.size() - 2];
        const std::string &v_outer = st0.reorder_vars.back();
        const LoopAnnotation a_inner = get_loop_annotation(st0, v_inner);
        const LoopAnnotation a_outer = get_loop_annotation(st0, v_outer);
        if (a_inner == LoopAnnotation::Serial &&
            (a_outer == LoopAnnotation::Parallel || a_outer == LoopAnnotation::Serial) &&
            !is_var_referenced_externally(base_tree, node.name, v_inner) &&
            !is_var_referenced_externally(base_tree, node.name, v_outer)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &mst = fs->stages[0];
                const std::string par_fused = v_outer + "_cegar_par";
                set_loop_annotation(mst, v_outer, LoopAnnotation::Serial);
                mst.fuses.push_back(FuseDirective{v_inner, v_outer, par_fused});
                mst.reorder_vars.pop_back();
                mst.reorder_vars.back() = par_fused;
                set_loop_annotation(mst, par_fused, LoopAnnotation::Parallel);
                emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
            }
        }
    }

    if (st0.stage_index == 0 && !hw_model.caps.sanitizer_active) {
        for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
            const SplitDirective &sp = st0.splits[sp_i];
            if (sp.is_rvar || sp.tail != TailStrategy::GuardWithIf) {
                continue;
            }
            int64_t dim_ext = 0;
            for (const DimBound &db : node.root_bounds) {
                if (db.var == sp.old_var) {
                    dim_ext = db.extent_est;
                    break;
                }
            }
            if (dim_ext < 2 * static_cast<int64_t>(sp.factor)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->stages[0].splits[sp_i].tail = TailStrategy::ShiftInwards;
                emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
            }
        }
    }

    const int elem_bytes = (std::max)(1, !node.output_types.empty() ? node.output_types[0].bytes() : 4);
    const int natural_v = (std::max)(2, cegar_lanes(node, hw_model));
    const int cache_line_elems =
        (std::max)(natural_v,
                   (hw.cache_hierarchy.cache_line_bytes > 0 ?
                        hw.cache_hierarchy.cache_line_bytes :
                        64) /
                       elem_bytes);
    if (!node.is_output && !node.root_bounds.empty() && orig->align_modulus < cache_line_elems) {
        ScheduleTree cand = base_tree;
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->align_dim_var =
                !fs->storage_order.empty() ? fs->storage_order[0] : node.root_bounds[0].var;
            fs->align_modulus = cache_line_elems;
            emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
        }
    }
}

void propose_cegar_vector_register_moves(const ScheduleTree &base_tree,
                                         const FuncNode &node,
                                         const FuncProfileMetrics &metrics,
                                         const HardwareModel &hw_model,
                                         const SearchConfig &stune,
                                         double alu_per_byte,
                                         std::vector<ScheduleMove> &out) {
    if (node.is_extern) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }

    const bool is_gpu = hw_model.caps.is_gpu;
    const bool is_scalarized =
        !is_gpu && (metrics.vector_loads == 0 && metrics.vector_stores == 0 && metrics.scalar_stores > 0);
    const bool high_alu = (metrics.bytes_loaded + metrics.bytes_stored > 0) &&
                          (alu_per_byte > stune.cegar_high_alu_per_byte);
    if (!is_scalarized && !high_alu) {
        return;
    }

    if (is_scalarized && !node.is_output &&
        orig->placement == PlacementKind::ComputeAt &&
        !orig->compute_at_func.empty() && !orig->compute_at_var.empty()) {
        const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
        if (cons != nullptr && !cons->stages.empty()) {
            const auto &rvars = cons->stages[0].reorder_vars;
            auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
            if (it != rvars.end() && (it + 1) != rvars.end()) {
                const std::string outer_var = *(it + 1);
                if (!is_fused_source_var(cons->stages[0], outer_var)) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                        fs->placement = PlacementKind::StoreAtComputeAt;
                        fs->store_at_func = orig->compute_at_func;
                        fs->store_at_var = rvars.back();
                        fs->compute_at_var = outer_var;
                        fs->hoist_storage = true;
                        fs->memory_type = MemoryType::Auto;
                        emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                        {node.name, orig->compute_at_func});
                    }
                }
            }
        }
    }

    if (is_gpu) {
        return;
    }

    const int natural_v = (std::max)(2, cegar_lanes(node, hw_model));
    const StageScheduleSpec &st0 = orig->stages[0];
    for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
        const SplitDirective &sp = st0.splits[sp_i];
        if (sp.is_rvar || get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
            sp.factor <= natural_v || min_downstream_split_factor(st0, sp.inner_var) != 1) {
            continue;
        }
        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->stages[0].splits[sp_i].factor = natural_v;
            if (fs->tile_x == sp.factor) {
                fs->tile_x = natural_v;
            }
            emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
        }
        break;
    }
}

void propose_cegar_locality_moves(const ScheduleTree &base_tree,
                                  const FuncNode &node,
                                  const FuncProfileMetrics &metrics,
                                  const HardwareModel &hw_model,
                                  const SearchConfig &stune,
                                  double alu_per_byte,
                                  std::vector<ScheduleMove> &out) {
    if (node.is_extern || hw_model.caps.is_gpu) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement != PlacementKind::ComputeRoot || orig->stages.empty()) {
        return;
    }
    if (metrics.bytes_loaded + metrics.bytes_stored == 0 ||
        alu_per_byte >= stune.cegar_low_alu_per_byte) {
        return;
    }

    const int natural_v = (std::max)(2, cegar_lanes(node, hw_model));
    if (node.root_bounds.empty() || node.root_bounds[0].extent_est < natural_v * 32) {
        return;
    }

    const StageScheduleSpec &st0 = orig->stages[0];
    const std::string &x_var = node.root_bounds[0].var;
    for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
        const SplitDirective &sp = st0.splits[sp_i];
        if (sp.is_rvar || sp.old_var != x_var ||
            get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
            is_fused_source_var(st0, sp.outer_var) ||
            is_var_referenced_externally(base_tree, node.name, sp.outer_var)) {
            continue;
        }
        const int sub_factor = (std::max)(2, stune.cegar_l2_subtile_factor);
        if (node.root_bounds[0].extent_est >= static_cast<int64_t>(sp.factor * sub_factor * 2)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &mst = fs->stages[0];
                const std::string x_out = sp.outer_var + "_l2o";
                split_loop_in_place(mst, sp.outer_var, x_out, sp.outer_var + "_l2i", sub_factor,
                                    st0.stage_index == 0 ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf,
                                    /*is_rvar=*/false);
                for (LoopBinding &lb : mst.bindings) {
                    if (lb.var == sp.outer_var && lb.annotation == LoopAnnotation::Parallel) {
                        lb.var = x_out;
                    }
                }
                fs->tile_x = sp.factor * sub_factor;
                emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
            }
        }
        break;
    }
}

// When profiling shows `node` recomputes too much, hoists it outward: stores it one loop out
// (`StoreAtComputeAt`, CPU) or moves it back to root using `baseline_tree`'s spec when possible.
void propose_outward_hoist(const ScheduleTree &base_tree,
                           const ScheduleTree *baseline_tree,
                           const FuncNode &node,
                           const FuncScheduleSpec &orig,
                           const FuncProfileMetrics &metrics,
                           bool is_gpu,
                           const SearchConfig &stune,
                           std::vector<ScheduleMove> &out) {
    if (node.is_output || node.is_extern || metrics.points_required_at_root == 0 ||
        !(static_cast<double>(metrics.points_computed) >
          stune.cegar_recompute_ratio * static_cast<double>(metrics.points_required_at_root))) {
        return;
    }
    if (orig.placement == PlacementKind::ComputeAt &&
        !orig.compute_at_func.empty() && !orig.compute_at_var.empty() && !is_gpu) {
        const FuncScheduleSpec *cons = base_tree.find_func(orig.compute_at_func);
        if (cons != nullptr && !cons->stages.empty()) {
            const auto &rvars = cons->stages[0].reorder_vars;
            auto it = std::find(rvars.begin(), rvars.end(), orig.compute_at_var);
            if (it != rvars.end() && (it + 1) != rvars.end()) {
                const std::string outer_store_var = *(it + 1);
                if (!is_fused_source_var(cons->stages[0], outer_store_var)) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                        fs->placement = PlacementKind::StoreAtComputeAt;
                        fs->store_at_func = orig.compute_at_func;
                        fs->store_at_var = outer_store_var;
                        fs->hoist_storage = true;
                        if (fs->memory_type == MemoryType::Stack ||
                            fs->memory_type == MemoryType::Register) {
                            fs->memory_type = MemoryType::Auto;
                        }
                        emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                        {node.name, orig.compute_at_func});
                    }
                }
            }
        }
    }
    if (orig.placement != PlacementKind::ComputeRoot && baseline_tree != nullptr) {
        if (const FuncScheduleSpec *root_tmpl = baseline_tree->find_func(node.name)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            std::set<std::string> mutated = {node.name};
            if (!orig.compute_at_func.empty()) {
                mutated.insert(orig.compute_at_func);
            }
            if (!has_upstream_attached_producers(cand, node.name)) {
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    *fs = *root_tmpl;
                    emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                    std::move(mutated));
                }
            } else if (!is_gpu && !orig.stages.empty()) {
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    clear_placement_anchors(*fs);
                    fs->memory_type = MemoryType::Auto;
                    if (!fs->stages[0].reorder_vars.empty()) {
                        const std::string &outermost = fs->stages[0].reorder_vars.back();
                        if (get_loop_annotation(fs->stages[0], outermost) == LoopAnnotation::Serial) {
                            set_loop_annotation(fs->stages[0], outermost, LoopAnnotation::Parallel);
                        }
                    }
                    emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                    std::move(mutated));
                }
            }
        }
    }
}

// When profiling shows computing `node` one loop deeper grows its work only a little, moves its
// `compute_at` one legal loop inward (or fuses a single-consumer root Func at that consumer's
// outermost loop on CPU).
void propose_inward_fusion_step(const ScheduleTree &base_tree,
                                const FuncNode &node,
                                const FuncScheduleSpec &orig,
                                const FuncProfileMetrics &metrics,
                                bool is_gpu,
                                const SearchConfig &stune,
                                std::vector<ScheduleMove> &out) {
    const uint64_t prod_req = (std::max)(uint64_t{1}, metrics.points_required_at_production);
    if (node.is_output || node.is_extern || metrics.points_required_inwards == 0 ||
        !(static_cast<double>(metrics.points_required_inwards) <=
          stune.cegar_inward_max_growth * static_cast<double>(prod_req))) {
        return;
    }
    if ((orig.placement == PlacementKind::ComputeAt ||
         orig.placement == PlacementKind::StoreAtComputeAt) &&
        !orig.compute_at_func.empty() && !orig.compute_at_var.empty()) {
        if (const FuncScheduleSpec *cons = base_tree.find_func(orig.compute_at_func)) {
            bool pushed_inward = false;
            for (const StageScheduleSpec &cst : cons->stages) {
                const auto &rvars = cst.reorder_vars;
                auto it = std::find(rvars.begin(), rvars.end(), orig.compute_at_var);
                if (it == rvars.end() || it == rvars.begin()) {
                    continue;
                }
                for (auto cand_it = it - 1;; --cand_it) {
                    const std::string &deeper_var = *cand_it;
                    const LoopAnnotation ann = get_loop_annotation(cst, deeper_var);
                    const bool legal_cpu =
                        (ann != LoopAnnotation::Vectorize && ann != LoopAnnotation::GPULane);
                    const bool legal_gpu =
                        !is_gpu || (ann != LoopAnnotation::GPUThread && ann != LoopAnnotation::GPULane);
                    if (legal_cpu && legal_gpu && !is_fused_source_var(cst, deeper_var)) {
                        ScheduleTree cand = base_tree;
                        clear_compute_with_links(cand, node.name);
                        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                            fs->compute_at_var = deeper_var;
                            emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                            {node.name, orig.compute_at_func});
                            pushed_inward = true;
                        }
                        break;
                    }
                    if (cand_it == rvars.begin()) {
                        break;
                    }
                }
                if (pushed_inward) {
                    break;
                }
            }
        }
    } else if (orig.placement == PlacementKind::ComputeRoot &&
               !is_hard_semantic_cut_node(node) && node.consumers.size() == 1 && !is_gpu) {
        const std::string &cons_name = node.consumers[0];
        const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
        if (cons != nullptr && cons->placement != PlacementKind::ComputeInline &&
            !cons->stages.empty() && cons->stages[0].reorder_vars.size() >= 2) {
            const std::string &outer_var = cons->stages[0].reorder_vars.back();
            const LoopAnnotation ann = get_loop_annotation(cons->stages[0], outer_var);
            if (ann != LoopAnnotation::Vectorize && !is_fused_source_var(cons->stages[0], outer_var)) {
                ScheduleTree cand = base_tree;
                clear_compute_with_links(cand, node.name);
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->placement = PlacementKind::ComputeAt;
                    fs->compute_at_func = cons_name;
                    fs->compute_at_var = outer_var;
                    fs->hoist_storage = true;
                    if (ann == LoopAnnotation::Parallel) {
                        for (StageScheduleSpec &st : fs->stages) {
                            for (LoopBinding &lb : st.bindings) {
                                if (lb.annotation == LoopAnnotation::Parallel) {
                                    lb.annotation = LoopAnnotation::Serial;
                                }
                            }
                        }
                    }
                    emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                    {node.name, cons_name});
                }
            }
        }
    }
}

// Steps a `compute_at` Func up to `ttune.max_lca_outward_steps` loops outward and
// `ttune.max_lca_inward_steps` loops inward along its host's loop nest.
void propose_lca_ladder(const ScheduleTree &base_tree,
                        const FuncNode &node,
                        const FuncScheduleSpec &orig,
                        bool is_gpu,
                        const TacticsConfig &ttune,
                        std::vector<ScheduleMove> &out) {
    const FuncScheduleSpec *cons = base_tree.find_func(orig.compute_at_func);
    if (cons == nullptr) {
        return;
    }
    for (const StageScheduleSpec &cst : cons->stages) {
        const auto &rvars = cst.reorder_vars;
        auto it = std::find(rvars.begin(), rvars.end(), orig.compute_at_var);
        if (it == rvars.end()) {
            continue;
        }
        const int cur_pos = static_cast<int>(std::distance(rvars.begin(), it));
        int outward_added = 0;
        for (int k = cur_pos + 1;
             k < static_cast<int>(rvars.size()) && outward_added < ttune.max_lca_outward_steps; ++k) {
            const std::string &outer_v = rvars[static_cast<size_t>(k)];
            if (is_fused_source_var(cst, outer_v)) {
                continue;
            }
            const LoopAnnotation ann = get_loop_annotation(cst, outer_v);
            if (ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane) {
                continue;
            }
            if (is_gpu && ann == LoopAnnotation::GPUBlock) {
                bool has_inner_gpu_block = false;
                for (int bk = 0; bk < k; ++bk) {
                    if (get_loop_annotation(cst, rvars[static_cast<size_t>(bk)]) ==
                        LoopAnnotation::GPUBlock) {
                        has_inner_gpu_block = true;
                        break;
                    }
                }
                if (has_inner_gpu_block) {
                    continue;
                }
            }
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->placement = PlacementKind::ComputeAt;
                fs->compute_at_var = outer_v;
                fs->store_at_func.clear();
                fs->store_at_var.clear();
                fs->fold_storage.reset();
                fs->bound_extents.clear();
                fs->hoist_storage = !is_gpu;
                fs->memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
                emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                {node.name, orig.compute_at_func});
                ++outward_added;
            }
        }
        int inward_added = 0;
        for (int k = cur_pos - 1; k >= 0 && inward_added < ttune.max_lca_inward_steps; --k) {
            const std::string &inner_v = rvars[static_cast<size_t>(k)];
            if (is_fused_source_var(cst, inner_v)) {
                continue;
            }
            const LoopAnnotation ann = get_loop_annotation(cst, inner_v);
            if (ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane ||
                ann == LoopAnnotation::Unroll) {
                continue;
            }
            if (is_gpu && ann == LoopAnnotation::GPUThread &&
                (orig.memory_type == MemoryType::Register || node.stages.size() >= 2)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->compute_at_var = inner_v;
                fs->bound_extents.clear();
                if (is_gpu && ann == LoopAnnotation::GPUThread) {
                    fs->memory_type = MemoryType::Auto;
                } else if (fs->memory_type == MemoryType::Stack ||
                           fs->memory_type == MemoryType::Register) {
                    fs->memory_type = MemoryType::Auto;
                }
                emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                {node.name, orig.compute_at_func});
                ++inward_added;
            }
        }
        break;
    }
}

// Fuses a root Func read by a single consumer at that consumer's outermost parallel (CPU) or
// GPU block loop.
void propose_root_to_parallel_anchor(const ScheduleTree &base_tree,
                                     const FuncGraphInfo &dag,
                                     const FuncNode &node,
                                     bool is_gpu,
                                     std::vector<ScheduleMove> &out) {
    const auto sites = collect_effective_read_sites(dag, base_tree, node.topo_index);
    if (sites.empty()) {
        return;
    }
    const int first_cons_idx = sites[0].first;
    for (const auto &[c_idx, _] : sites) {
        if (c_idx != first_cons_idx) {
            return;
        }
    }
    const std::string &cons_name = dag.nodes[first_cons_idx].name;
    const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
    if (cons == nullptr || cons->placement == PlacementKind::ComputeInline || cons->stages.empty()) {
        return;
    }
    for (int k = static_cast<int>(cons->stages[0].reorder_vars.size()) - 1; k >= 0; --k) {
        const std::string &cand_v = cons->stages[0].reorder_vars[static_cast<size_t>(k)];
        const LoopAnnotation ann = get_loop_annotation(cons->stages[0], cand_v);
        if ((!is_gpu && ann == LoopAnnotation::Parallel) ||
            (is_gpu && ann == LoopAnnotation::GPUBlock)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->placement = PlacementKind::ComputeAt;
                fs->compute_at_func = cons_name;
                fs->compute_at_var = cand_v;
                fs->hoist_storage = !is_gpu;
                fs->memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
                emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id,
                                {node.name, cons_name});
            }
            break;
        }
    }
}

void propose_placement_and_lca_moves(const ScheduleTree &base_tree,
                                     const ScheduleTree *baseline_tree,
                                     const FuncGraphInfo &dag,
                                     const FuncNode &node,
                                     const FuncProfileMetrics &metrics,
                                     const HardwareModel &hw_model,
                                     const SearchConfig &stune,
                                     const TacticsConfig &ttune,
                                     std::vector<ScheduleMove> &out) {
    const bool is_gpu = hw_model.caps.is_gpu;
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr) {
        return;
    }

    propose_outward_hoist(base_tree, baseline_tree, node, *orig, metrics, is_gpu, stune, out);
    propose_inward_fusion_step(base_tree, node, *orig, metrics, is_gpu, stune, out);

    const bool hard_cut = node.is_output || node.is_extern || node.pyramid_octave >= 1 ||
                          node.cut_reason == CutReason::MultiscaleBoundary ||
                          node.cut_reason == CutReason::HistogramScatter ||
                          node.cut_reason == CutReason::SequentialRecurrence ||
                          node.cut_reason == CutReason::DataDependentGather;
    if (hard_cut || orig->placement == PlacementKind::ComputeInline) {
        return;
    }

    if ((orig->placement == PlacementKind::ComputeAt ||
         orig->placement == PlacementKind::StoreAtComputeAt) &&
        !orig->compute_at_func.empty() && !orig->compute_at_var.empty()) {
        propose_lca_ladder(base_tree, node, *orig, is_gpu, ttune, out);
    } else if (orig->placement == PlacementKind::ComputeRoot) {
        propose_root_to_parallel_anchor(base_tree, dag, node, is_gpu, out);
    }
}

// `focus_node`, then its producers and their producers (first-seen order, no duplicates).
std::vector<int> collect_clone_candidates(const FuncGraphInfo &dag, const FuncNode &focus_node) {
    std::vector<int> candidate_indices = {focus_node.topo_index};
    std::set<int> seen_cand = {focus_node.topo_index};
    for (const std::string &pname : focus_node.producers) {
        if (const FuncNode *pn = dag.find_node(pname)) {
            if (seen_cand.insert(pn->topo_index).second) {
                candidate_indices.push_back(pn->topo_index);
            }
            for (const std::string &gpname : pn->producers) {
                if (const FuncNode *gpn = dag.find_node(gpname)) {
                    if (seen_cand.insert(gpn->topo_index).second) {
                        candidate_indices.push_back(gpn->topo_index);
                    }
                }
            }
        }
    }
    return candidate_indices;
}

// The loop a `SplitCone` clone of `pnode` is computed at for one consumer branch: the root Func
// hosting `direct_caller` and its outermost parallel (CPU) or GPU block loop, plus the serial loop
// just inside it on CPU.
struct BranchTarget {
    std::string direct_caller;
    int host_idx = -1;
    std::string outer_var;
    std::string inner_var;
};

// Resolves one `BranchTarget` per consumer of `pnode`, sorted by descending host index. Fails
// unless every consumer resolves to a single root host and there are at least two hosts.
bool resolve_branch_targets(const ScheduleTree &base_tree,
                            const FuncGraphInfo &dag,
                            const FuncNode &pnode,
                            bool is_gpu,
                            std::vector<BranchTarget> &branches) {
    std::set<int> distinct_hosts;
    for (const std::string &dc_name : pnode.consumers) {
        const FuncNode *dc_node = dag.find_node(dc_name);
        if (!dc_node || is_extern_func(*dc_node)) {
            return false;
        }
        std::vector<int> q = {dc_node->topo_index};
        std::set<int> visited;
        std::set<int> root_hosts;
        while (!q.empty()) {
            const int cur = q.back();
            q.pop_back();
            if (!visited.insert(cur).second) {
                continue;
            }
            const FuncScheduleSpec &cs = base_tree.funcs[cur];
            if (cs.placement == PlacementKind::ComputeInline) {
                for (const std::string &nxt : dag.nodes[cur].consumers) {
                    if (const FuncNode *nn = dag.find_node(nxt)) {
                        q.push_back(nn->topo_index);
                    }
                }
            } else if ((cs.placement == PlacementKind::ComputeAt ||
                        cs.placement == PlacementKind::StoreAtComputeAt) &&
                       !cs.compute_at_func.empty()) {
                if (const FuncNode *an = dag.find_node(cs.compute_at_func)) {
                    q.push_back(an->topo_index);
                }
            } else if (cs.placement == PlacementKind::ComputeRoot) {
                root_hosts.insert(cur);
            }
        }
        if (root_hosts.size() != 1) {
            return false;
        }
        const int h_idx = *root_hosts.begin();
        const FuncScheduleSpec &h_spec = base_tree.funcs[h_idx];
        if (is_extern_func(dag.nodes[h_idx]) || h_spec.stages.empty() ||
            h_spec.placement != PlacementKind::ComputeRoot) {
            return false;
        }
        std::string outer_v;
        std::string inner_v;
        size_t host_stage_idx = 0;
        if (dc_name == dag.nodes[h_idx].name) {
            for (const EdgeFootprint &ef : dag.nodes[h_idx].incoming_edges) {
                if (ef.producer_name == pnode.name && ef.consumer_stage >= 0 &&
                    static_cast<size_t>(ef.consumer_stage) < h_spec.stages.size()) {
                    host_stage_idx = static_cast<size_t>(ef.consumer_stage);
                    break;
                }
            }
        }
        const StageScheduleSpec &hst0 = h_spec.stages[host_stage_idx];
        for (int k = static_cast<int>(hst0.reorder_vars.size()) - 1; k >= 0; --k) {
            const std::string &vn = hst0.reorder_vars[static_cast<size_t>(k)];
            const LoopAnnotation ann = get_loop_annotation(hst0, vn);
            if ((is_gpu && ann == LoopAnnotation::GPUBlock) ||
                (!is_gpu && ann == LoopAnnotation::Parallel)) {
                outer_v = vn;
                if (!is_gpu && k >= 1 &&
                    get_loop_annotation(hst0, hst0.reorder_vars[static_cast<size_t>(k - 1)]) ==
                        LoopAnnotation::Serial) {
                    inner_v = hst0.reorder_vars[static_cast<size_t>(k - 1)];
                }
                break;
            }
        }
        if (outer_v.empty()) {
            return false;
        }
        distinct_hosts.insert(h_idx);
        branches.push_back(BranchTarget{dc_name, h_idx, outer_v, inner_v});
    }
    if (distinct_hosts.size() < 2) {
        return false;
    }
    std::stable_sort(branches.begin(), branches.end(),
                     [](const BranchTarget &a, const BranchTarget &b) {
                         return a.host_idx > b.host_idx;
                     });
    return true;
}

// Copies `base_tree` with `pnode` prepared for cloning: Funcs computed inside `pnode` are inlined
// and every branch but the first (the primary, which keeps `pnode` itself) gets a `SplitCone`
// clone at its host loop. Adds the clone hosts to `mutated`.
ScheduleTree build_clone_cone_tree(const ScheduleTree &base_tree,
                                   const FuncGraphInfo &dag,
                                   const FuncNode &pnode,
                                   const std::vector<BranchTarget> &branches,
                                   bool is_gpu,
                                   int v_lanes,
                                   const TacticsConfig &ttune,
                                   std::set<std::string> &mutated) {
    ScheduleTree cand = base_tree;
    clear_compute_with_links(cand, pnode.name);
    for (size_t ui = 0; ui < cand.funcs.size(); ++ui) {
        FuncScheduleSpec &ufs = cand.funcs[ui];
        if ((ufs.placement == PlacementKind::ComputeAt ||
             ufs.placement == PlacementKind::StoreAtComputeAt) &&
            (ufs.compute_at_func == pnode.name || ufs.store_at_func == pnode.name)) {
            clear_compute_with_links(cand, dag.nodes[ui].name);
            ufs.placement = PlacementKind::ComputeInline;
            ufs.stages.clear();
        }
    }
    FuncScheduleSpec *fs = cand.find_func(pnode.name);
    if (!fs) {
        return cand;
    }
    for (size_t bi = 1; bi < branches.size(); ++bi) {
        const BranchTarget &br = branches[bi];
        StagingSpec ci;
        ci.kind = StagingKind::SplitCone;
        ci.consumer_funcs.push_back(br.direct_caller);
        ci.anchor_func = dag.nodes[br.host_idx].name;
        if (!is_gpu && !br.inner_var.empty()) {
            ci.store_at_var = br.outer_var;
            ci.compute_at_var = br.inner_var;
            ci.hoist_storage = true;
        } else {
            ci.compute_at_var = br.outer_var;
            ci.hoist_storage = !is_gpu;
        }
        ci.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
        ci.vec_lanes = v_lanes;
        ci.bx = ttune.clone_block_x;
        ci.by = ttune.clone_block_y;
        fs->stagings.push_back(std::move(ci));
        mutated.insert(dag.nodes[br.host_idx].name);
    }
    return cand;
}

// Moves the primary branch's `pnode` (`fs`) into its host: next to the direct caller when that is
// already fused in the host, else at the host's parallel / block loop, with a fresh vectorized
// (CPU) or thread-mapped (GPU) stage-0 loop nest.
void place_primary_clone(FuncScheduleSpec &fs,
                         const ScheduleTree &base_tree,
                         const FuncGraphInfo &dag,
                         const FuncNode &pnode,
                         const BranchTarget &prim,
                         bool is_gpu,
                         int v_lanes,
                         const TacticsConfig &ttune) {
    const FuncScheduleSpec &prim_dc_spec = base_tree.funcs[dag.find_node(prim.direct_caller)->topo_index];
    const bool prim_dc_fused_in_host =
        ((prim_dc_spec.placement == PlacementKind::ComputeAt ||
          prim_dc_spec.placement == PlacementKind::StoreAtComputeAt) &&
         prim_dc_spec.compute_at_func == dag.nodes[prim.host_idx].name &&
         !prim_dc_spec.compute_at_var.empty());
    if (prim_dc_fused_in_host) {
        fs.placement = PlacementKind::ComputeAt;
        fs.compute_at_func = dag.nodes[prim.host_idx].name;
        fs.compute_at_var = prim_dc_spec.compute_at_var;
        fs.store_at_func.clear();
        fs.store_at_var.clear();
        fs.hoist_storage = !is_gpu;
        fs.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
    } else if (!is_gpu && !prim.inner_var.empty()) {
        fs.placement = PlacementKind::StoreAtComputeAt;
        fs.store_at_func = dag.nodes[prim.host_idx].name;
        fs.store_at_var = prim.outer_var;
        fs.compute_at_func = dag.nodes[prim.host_idx].name;
        fs.compute_at_var = prim.inner_var;
        fs.hoist_storage = true;
        fs.memory_type = MemoryType::Auto;
    } else {
        fs.placement = PlacementKind::ComputeAt;
        fs.compute_at_func = dag.nodes[prim.host_idx].name;
        fs.compute_at_var = prim.outer_var;
        fs.hoist_storage = !is_gpu;
        fs.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
    }

    const std::vector<std::string> p_vars = get_pure_storage_args(pnode);
    if (!p_vars.empty()) {
        StageScheduleSpec clean_st;
        clean_st.stage_index = 0;
        clean_st.reorder_vars = p_vars;
        if (!is_gpu && v_lanes > 1) {
            split_loop_in_place(clean_st, p_vars[0], "pg_vxo", "pg_vxi", v_lanes, TailStrategy::GuardWithIf,
                                /*is_rvar=*/false);
            set_loop_annotation(clean_st, "pg_vxi", LoopAnnotation::Vectorize);
        } else if (is_gpu) {
            for (size_t d = 0; d < (std::min)(size_t{2}, p_vars.size()); ++d) {
                set_loop_annotation(clean_st, p_vars[d], LoopAnnotation::GPUThread);
            }
        }
        fs.stages = {std::move(clean_st)};
        fs.tile_x = v_lanes;
        fs.tile_y = 1;
        fs.unroll_factor = 1;
    }
    fs.est_roofline_ns *= ttune.soft_cut_clone_roofline_scale;
}

// Returns true when soft-cut root `pnode` is legally eligible for `clone_in` dissolution and
// recomputation across `m` consumers costs less than DRAM traffic at the machine's ridge point.
bool is_soft_cut_eligible_for_cloning(const ScheduleTree &base_tree,
                                      const FuncGraphInfo &dag,
                                      const FuncNode &pnode,
                                      const GrammarConfig &gtune,
                                      double ridge,
                                      int64_t &alu_ops_out,
                                      double &rhs_dram_out) {
    const FuncScheduleSpec *orig = base_tree.find_func(pnode.name);
    if (!orig || orig->placement != PlacementKind::ComputeRoot ||
        orig->has_lock(ScheduleLock::Placement) ||
        has_staging(*orig, StagingKind::SplitCone) ||
        is_hard_semantic_cut_node(pnode) ||
        num_func_stages(pnode) != 1 ||
        any_outgoing_edge_has_gather(dag, pnode)) {
        return false;
    }
    for (size_t ui = 0; ui < base_tree.funcs.size(); ++ui) {
        const FuncScheduleSpec &ufs = base_tree.funcs[ui];
        if ((ufs.placement == PlacementKind::ComputeAt ||
             ufs.placement == PlacementKind::StoreAtComputeAt) &&
            (ufs.compute_at_func == pnode.name || ufs.store_at_func == pnode.name)) {
            if (!can_inline_func(dag.nodes[ui]) || ufs.has_lock(ScheduleLock::Placement)) {
                return false;
            }
        }
    }
    const size_t m = pnode.consumers.size();
    if (m < 2 || static_cast<int>(m) > gtune.clone_in_max_consumers) {
        return false;
    }
    alu_ops_out = total_node_alu_ops(pnode);
    const double lhs_flops =
        static_cast<double>(m - 1) * static_cast<double>((std::max)(int64_t{1}, alu_ops_out));
    rhs_dram_out = ridge * static_cast<double>(m + 1) *
                   static_cast<double>((std::max)(1, pnode.bytes_per_point));
    return lhs_flops < rhs_dram_out;
}

void propose_soft_cut_clone_in_moves(const ScheduleTree &base_tree,
                                     const FuncGraphInfo &dag,
                                     const FuncNode &focus_node,
                                     const HardwareModel &hw_model,
                                     const GrammarConfig &gtune,
                                     const TacticsConfig &ttune,
                                     std::vector<ScheduleMove> &out) {
    if (gtune.clone_in_max_consumers < 2) {
        return;
    }

    const std::vector<int> candidate_indices = collect_clone_candidates(dag, focus_node);
    const bool is_gpu = hw_model.caps.is_gpu;
    const HardwareProfile &hw = hw_model.raw_profile;
    const double ridge = (std::max)(1.0, hw.memory_system.ridge_point_flops_per_byte);

    for (int p_idx : candidate_indices) {
        if (p_idx < 0 || p_idx >= static_cast<int>(dag.nodes.size())) {
            continue;
        }
        const FuncNode &pnode = dag.nodes[p_idx];
        int64_t alu_ops = 0;
        double rhs_dram = 0.0;
        if (!is_soft_cut_eligible_for_cloning(base_tree, dag, pnode, gtune, ridge, alu_ops, rhs_dram)) {
            continue;
        }

        std::vector<BranchTarget> branches;
        if (!resolve_branch_targets(base_tree, dag, pnode, is_gpu, branches)) {
            continue;
        }

        std::set<std::string> mutated = {pnode.name};
        const int v_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, hw);
        ScheduleTree cand =
            build_clone_cone_tree(base_tree, dag, pnode, branches, is_gpu, v_lanes, ttune, mutated);
        FuncScheduleSpec *fs = cand.find_func(pnode.name);
        if (!fs) {
            continue;
        }

        const BranchTarget &prim = branches[0];
        const FuncNode &prim_dc = *dag.find_node(prim.direct_caller);
        const bool can_inline_prim = can_inline_func(pnode) && alu_ops <= gtune.max_inlined_ast_ops / 2;
        if (can_inline_prim) {
            int sites_in_dc = 0;
            for (const EdgeFootprint &ef : prim_dc.incoming_edges) {
                if (ef.producer_name == pnode.name) {
                    sites_in_dc += (std::max)(1, ef.call_site_count);
                }
            }
            const double inline_extra_flops =
                static_cast<double>((std::max)(0, sites_in_dc + static_cast<int>(pnode.consumers.size()) - 2)) *
                static_cast<double>((std::max)(int64_t{1}, alu_ops));
            if (inline_extra_flops < rhs_dram) {
                ScheduleTree inline_cand = cand;
                if (FuncScheduleSpec *ifs = inline_cand.find_func(pnode.name)) {
                    ifs->placement = PlacementKind::ComputeInline;
                    ifs->stages.clear();
                    ifs->est_roofline_ns *= ttune.soft_cut_inline_roofline_scale;
                    emit_move(out, "CloneSoftCutInline", pnode.name, std::move(inline_cand),
                              dag.nodes[prim.host_idx].subgraph_id, mutated, ttune.soft_cut_inline_priority);
                }
            }
        }

        place_primary_clone(*fs, base_tree, dag, pnode, prim, is_gpu, v_lanes, ttune);
        mutated.insert(dag.nodes[prim.host_idx].name);
        emit_move(out, "CloneSoftCut", pnode.name, std::move(cand),
                  dag.nodes[prim.host_idx].subgraph_id, std::move(mutated), ttune.soft_cut_clone_priority);
    }
}

void propose_never_partition_and_prefetch_moves(const ScheduleTree &base_tree,
                                                const FuncGraphInfo &dag,
                                                const TraceReport *trace,
                                                const FuncNode &node,
                                                const HardwareModel &hw_model,
                                                std::vector<ScheduleMove> &out) {
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (!orig || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }

    if (!orig->never_partition_all && !orig->has_lock(ScheduleLock::Stages)) {
        bool has_clamp_or_stencil = node.has_boundary_clamp_select || node.pyramid_octave >= 1;
        for (const EdgeFootprint &ef : node.incoming_edges) {
            if (!ef.is_pointwise || ef.is_downsample || ef.is_upsample) {
                has_clamp_or_stencil = true;
                break;
            }
        }
        if (has_clamp_or_stencil) {
            ScheduleTree cand = base_tree;
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->never_partition_all = true;
                emit_local_move(out, "ToggleNeverPartition", node.name, std::move(cand),
                                node.subgraph_id, {node.name});
            }
        }
    }

    if (!hw_model.caps.is_gpu && orig->placement == PlacementKind::ComputeRoot &&
        !orig->has_lock(ScheduleLock::Stages) && orig->stages[0].prefetches.empty()) {
        SimulatedStage sim = simulate_stage_loops(node, trace, orig->stages[0]);
        std::string scan_var;
        if (sim.valid && sim.inner_to_outer.size() >= 2) {
            for (const SimulatedLoop &sl : sim.inner_to_outer) {
                if (!sl.is_rvar && sl.annotation == LoopAnnotation::Serial && sl.total_extent_est >= 4) {
                    scan_var = sl.var;
                    break;
                }
            }
        }
        const uint64_t l1_bytes = hw_model.raw_profile.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                      hw_model.raw_profile.cache_hierarchy.l1d_bytes_per_core :
                                      32768ULL;
        if (!scan_var.empty()) {
            for (const std::string &pname : node.producers) {
                const FuncNode *pn = dag.find_node(pname);
                const FuncScheduleSpec *ps = pn ? base_tree.find_func(pn->name) : nullptr;
                if (!pn || !ps || is_extern_func(*pn) || ps->placement != PlacementKind::ComputeRoot ||
                    static_cast<uint64_t>((std::max)(int64_t{0}, pn->estimated_root_bytes)) < l1_bytes) {
                    continue;
                }
                ScheduleTree cand = base_tree;
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->stages[0].prefetches.push_back(PrefetchSpec{pn->name, scan_var, scan_var, 2});
                    emit_local_move(out, "InjectPrefetch", node.name, std::move(cand),
                                    node.subgraph_id, {node.name});
                }
                break;
            }
        }
    }
}

void propose_cross_cut_storage_order_moves(const ScheduleTree &base_tree,
                                           const FuncGraphInfo &dag,
                                           const FuncNode &node,
                                           std::vector<ScheduleMove> &out) {
    if (node.is_output || node.is_extern || node.root_bounds.size() < 2 || node.consumers.empty()) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (!orig || orig->placement != PlacementKind::ComputeRoot || orig->has_lock(ScheduleLock::Storage)) {
        return;
    }
    const std::vector<std::string> p_args = get_pure_storage_args(node);
    if (p_args.size() < 2) {
        return;
    }
    for (const std::string &cname : node.consumers) {
        const FuncNode *cn = dag.find_node(cname);
        if (!cn || cn->preferred_reuse_lane_dim < 1 ||
            static_cast<size_t>(cn->preferred_reuse_lane_dim) >= p_args.size()) {
            continue;
        }
        const int target_dim = cn->preferred_reuse_lane_dim;
        std::vector<std::string> new_order;
        new_order.reserve(p_args.size());
        new_order.push_back(p_args[static_cast<size_t>(target_dim)]);
        for (size_t d = 0; d < p_args.size(); ++d) {
            if (static_cast<int>(d) != target_dim) {
                new_order.push_back(p_args[d]);
            }
        }
        if (orig->storage_order == new_order) {
            continue;
        }
        ScheduleTree cand = base_tree;
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->storage_order = std::move(new_order);
            fs->align_dim_var = fs->storage_order[0];
            emit_local_move(out, "AlignStorage", node.name, std::move(cand), node.subgraph_id, {node.name});
        }
        break;
    }
}

// One tiled pure axis of a Func's stage 0 that `propose_tile_axis_moves` halves and doubles.
struct TileAxis {
    std::string dim;
    // `tile_x` or `tile_y`, and the other one (for the GPU threads-per-block check).
    int FuncScheduleSpec::*tile;
    int FuncScheduleSpec::*cross_tile;
    // Split index the other axis already claimed (-1 for none).
    int skip_split;
    // Smallest factor when the split's inner loop is vectorized, and otherwise.
    int min_vectorized_factor;
    int min_factor;
    int max_factor;
    // Whether a new factor must stay a multiple of the splits nested inside this one.
    bool keep_inner_splits_divisible;
};

// Proposes halving and doubling the stage-0 split of `axis`. Returns the split's index, or -1.
int propose_tile_axis_moves(const ScheduleTree &base_tree,
                            const FuncScheduleSpec &orig,
                            const FuncNode &node,
                            const TileAxis &axis,
                            const HardwareModel &hw_model,
                            const TacticsConfig &ttune,
                            std::vector<ScheduleMove> &out) {
    const StageScheduleSpec &st0 = orig.stages[0];
    const int cur_tile = orig.*axis.tile;
    int split_idx = -1;
    for (size_t i = 0; i < st0.splits.size(); ++i) {
        if (static_cast<int>(i) == axis.skip_split) {
            continue;
        }
        const SplitDirective &sp = st0.splits[i];
        if (!sp.is_rvar && (sp.old_var == axis.dim || (cur_tile > 1 && sp.factor == cur_tile))) {
            split_idx = static_cast<int>(i);
            break;
        }
    }
    if (split_idx < 0) {
        return -1;
    }

    const SplitDirective &tile_sp = st0.splits[static_cast<size_t>(split_idx)];
    const int old_f = tile_sp.factor;
    const LoopAnnotation inner_ann = get_loop_annotation(st0, tile_sp.inner_var);
    const int inner_min = min_downstream_split_factor(st0, tile_sp.inner_var);
    const int min_f = (std::max)(inner_min, inner_ann == LoopAnnotation::Vectorize ?
                                                axis.min_vectorized_factor :
                                                axis.min_factor);

    for (int new_f : {(std::max)(1, old_f / 2), old_f * 2}) {
        if (new_f < min_f || new_f > axis.max_factor || new_f == old_f) {
            continue;
        }
        if (axis.keep_inner_splits_divisible && inner_min > 1 && (new_f % inner_min) != 0) {
            continue;
        }
        if (hw_model.caps.is_gpu && inner_ann == LoopAnnotation::GPUThread) {
            const int cross = (std::max)(1, orig.*axis.cross_tile);
            if (new_f * cross >
                (std::max)(ttune.min_gpu_threads_per_block, hw_model.caps.max_gpu_workgroup_threads)) {
                continue;
            }
        }
        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->stages[0].splits[static_cast<size_t>(split_idx)].factor = new_f;
            fs->*axis.tile = new_f;
            if (new_f > old_f && fs->memory_type == MemoryType::Stack) {
                fs->memory_type = MemoryType::Auto;
            }
            if (fs->fold_storage.has_value() && fs->fold_storage->dim_var == axis.dim &&
                fs->fold_storage->factor > 0) {
                fs->fold_storage->factor = (std::max)(fs->fold_storage->factor, new_f * 2);
            }
            emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
        }
    }
    return split_idx;
}

void propose_active_stage_unroll_moves(const ScheduleTree &base_tree,
                                       const FuncScheduleSpec &orig,
                                       const FuncNode &node,
                                       bool only_rvar_splits,
                                       std::vector<ScheduleMove> &out) {
    const size_t target_stage_pos = orig.stages.size() > 1 ? (orig.stages.size() - 1) : 0;
    const StageScheduleSpec &active_st = orig.stages[target_stage_pos];

    int existing_unroll_split = -1;
    std::string existing_unroll_var;
    for (size_t i = 0; i < active_st.splits.size(); ++i) {
        const SplitDirective &sp = active_st.splits[i];
        if (only_rvar_splits && !sp.is_rvar) {
            continue;
        }
        if (get_loop_annotation(active_st, sp.inner_var) == LoopAnnotation::Unroll &&
            min_downstream_split_factor(active_st, sp.inner_var) == 1) {
            existing_unroll_split = static_cast<int>(i);
            existing_unroll_var = sp.inner_var;
            break;
        }
    }

    for (int u : {1, 2, 4}) {
        if (u == orig.unroll_factor) {
            continue;
        }
        if (existing_unroll_split >= 0) {
            ScheduleTree cand = base_tree;
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &st = fs->stages[target_stage_pos];
                if (u == 1) {
                    set_loop_annotation(st, existing_unroll_var, LoopAnnotation::Serial);
                } else {
                    st.splits[static_cast<size_t>(existing_unroll_split)].factor = u;
                    set_loop_annotation(st, existing_unroll_var, LoopAnnotation::Unroll);
                }
                fs->unroll_factor = u;
                emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
            }
            continue;
        }
        if (u <= 1) {
            continue;
        }
        for (const std::string &rv : active_st.reorder_vars) {
            if (get_loop_annotation(active_st, rv) != LoopAnnotation::Serial ||
                is_fused_source_var(active_st, rv) ||
                is_var_referenced_externally(base_tree, node.name, rv)) {
                continue;
            }
            bool is_rvar = false;
            bool is_seq_rvar = false;
            classify_stage_loop_rvar(node, active_st.stage_index, rv, is_rvar, is_seq_rvar);
            if (is_seq_rvar || (only_rvar_splits && !is_rvar)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &st = fs->stages[target_stage_pos];
                const std::string u_inner = rv + "_cd_ui";
                split_loop_in_place(st, rv, rv + "_cd_uo", u_inner, u, TailStrategy::GuardWithIf, is_rvar);
                set_loop_annotation(st, u_inner, LoopAnnotation::Unroll, is_rvar);
                fs->unroll_factor = u;
                emit_local_move(out, "Neighbor", node.name, std::move(cand), node.subgraph_id, {node.name});
            }
            break;
        }
    }
}

void propose_tile_and_unroll_moves(const ScheduleTree &base_tree,
                                   const FuncNode &node,
                                   const HardwareModel &hw_model,
                                   const TacticsConfig &ttune,
                                   std::vector<ScheduleMove> &out) {
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }
    if (node.stages.empty() || node.stages[0].pure_dims.empty()) {
        return;
    }

    const int natural_v = cegar_lanes(node, hw_model);
    const bool is_gpu = hw_model.caps.is_gpu;
    bool has_gpu_block_reg_link = is_gpu && orig->memory_type == MemoryType::Register;
    if (is_gpu && !has_gpu_block_reg_link) {
        for (const FuncScheduleSpec &fs : base_tree.funcs) {
            if (fs.placement == PlacementKind::ComputeAt &&
                fs.compute_at_func == node.name &&
                fs.memory_type == MemoryType::Register) {
                has_gpu_block_reg_link = true;
                break;
            }
        }
    }
    if (!has_gpu_block_reg_link) {
        const TileAxis x_axis{node.stages[0].pure_dims[0].var, &FuncScheduleSpec::tile_x,
                              &FuncScheduleSpec::tile_y, /*skip_split=*/-1,
                              /*min_vectorized_factor=*/natural_v, /*min_factor=*/2,
                              ttune.max_tile_x_factor,
                              /*keep_inner_splits_divisible=*/true};
        const int tx_split_idx = propose_tile_axis_moves(base_tree, *orig, node, x_axis, hw_model, ttune, out);
        if (node.stages[0].pure_dims.size() >= 2) {
            const TileAxis y_axis{node.stages[0].pure_dims[1].var, &FuncScheduleSpec::tile_y,
                                  &FuncScheduleSpec::tile_x, tx_split_idx,
                                  /*min_vectorized_factor=*/1, /*min_factor=*/1,
                                  ttune.max_tile_y_factor,
                                  /*keep_inner_splits_divisible=*/false};
            propose_tile_axis_moves(base_tree, *orig, node, y_axis, hw_model, ttune, out);
        }
    }
    propose_active_stage_unroll_moves(base_tree, *orig, node, has_gpu_block_reg_link, out);
}

class BottleneckRefinementTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "BottleneckRefinement";
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        std::vector<int> local_bottlenecks;
        const std::vector<int> *b_indices = ctx.bottleneck_indices;
        if (b_indices == nullptr) {
            if (ctx.telemetry == nullptr || ctx.telemetry->empty()) {
                return;
            }
            std::vector<std::pair<int, double>> ranked;
            for (const auto &[fname, m] : *ctx.telemetry) {
                if (const FuncNode *fn = ctx.dag.find_node(fname)) {
                    if (!fn->is_extern) {
                        ranked.emplace_back(fn->topo_index, m.time_ns + m.device_copy_time_ns);
                    }
                }
            }
            std::stable_sort(ranked.begin(), ranked.end(),
                             [](const auto &a, const auto &b) { return a.second > b.second; });
            const size_t keep = std::min<size_t>(
                static_cast<size_t>(std::max(1, ctx.tuning.search.nnls_top_bottlenecks)),
                ranked.size());
            for (size_t i = 0; i < keep; ++i) {
                local_bottlenecks.push_back(ranked[i].first);
            }
            b_indices = &local_bottlenecks;
        }

        const SearchConfig &stune = ctx.tuning.search;
        const size_t start_count = out.size();
        for (size_t bi = 0; bi < b_indices->size(); ++bi) {
            const int b_idx = (*b_indices)[bi];
            if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
            FuncProfileMetrics metrics;
            if (ctx.telemetry != nullptr) {
                auto mit = ctx.telemetry->find(node.name);
                if (mit != ctx.telemetry->end()) {
                    metrics = mit->second;
                }
            }

            aslog(2) << "ProfileGuided [Phase 4]: bottleneck #" << (bi + 1) << " '" << node.name
                     << "' (time=" << ((metrics.time_ns + metrics.device_copy_time_ns) * 1e-6)
                     << " ms)\n";

            const FuncScheduleSpec *cur_spec = base_tree.find_func(node.name);
            const bool lock_placement = cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::Placement);
            const bool lock_stages = cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::Stages);
            const bool lock_splits = cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::SplitFactors);

            if (!lock_stages) {
                propose_gather_scatter_moves(base_tree, node, metrics, ctx.hw_model, out);
                const double alu_per_byte = estimate_func_alu_per_byte(node, metrics);
                propose_cegar_utilization_moves(base_tree, node, metrics, ctx.hw_model, stune, out);
                propose_cegar_vector_register_moves(
                    base_tree, node, metrics, ctx.hw_model, stune, alu_per_byte, out);
                propose_cegar_locality_moves(
                    base_tree, node, metrics, ctx.hw_model, stune, alu_per_byte, out);
            }
            if (!lock_placement) {
                propose_placement_and_lca_moves(
                    base_tree, ctx.baseline_tree, ctx.dag, node, metrics, ctx.hw_model, stune,
                    ctx.tuning.tactics, out);
                propose_soft_cut_clone_in_moves(
                    base_tree, ctx.dag, node, ctx.hw_model, ctx.tuning.grammar, ctx.tuning.tactics, out);
            }
            propose_never_partition_and_prefetch_moves(
                base_tree, ctx.dag, ctx.trace, node, ctx.hw_model, out);
            propose_cross_cut_storage_order_moves(base_tree, ctx.dag, node, out);
            if (!lock_splits) {
                propose_tile_and_unroll_moves(base_tree, node, ctx.hw_model, ctx.tuning.tactics, out);
            }

            if (bi == 0 && ctx.hw_model.caps.supports_cuda_max_registers &&
                !ctx.tuning.grammar.gpu_max_registers_candidates.empty()) {
                int root_k_idx = node.topo_index;
                if (cur_spec != nullptr && cur_spec->placement != PlacementKind::ComputeRoot &&
                    !cur_spec->compute_at_func.empty()) {
                    if (const FuncNode *rn = ctx.dag.find_node(cur_spec->compute_at_func)) {
                        root_k_idx = rn->topo_index;
                    }
                }
                if (root_k_idx >= 0 && root_k_idx < static_cast<int>(base_tree.funcs.size()) &&
                    base_tree.funcs[root_k_idx].placement == PlacementKind::ComputeRoot &&
                    !base_tree.funcs[root_k_idx].has_lock(ScheduleLock::Storage)) {
                    for (int cap : ctx.tuning.grammar.gpu_max_registers_candidates) {
                        if (cap <= 0 || base_tree.funcs[root_k_idx].gpu_max_registers == cap) {
                            continue;
                        }
                        ScheduleTree reg_cand = base_tree;
                        if (bind_execution_unit(
                                reg_cand, root_k_idx, 0, {}, {},
                                {TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", cap}})) {
                            emit_local_move(out, "MaxRegisters", ctx.dag.nodes[root_k_idx].name,
                                            std::move(reg_cand), ctx.dag.nodes[root_k_idx].subgraph_id,
                                            {ctx.dag.nodes[root_k_idx].name});
                        }
                    }
                }
            }
        }
        for (size_t i = start_count; i < out.size(); ++i) {
            if (std::isnan(out[i].estimated_delta_ns)) {
                out[i].estimated_delta_ns = ctx.tuning.tactics.local_rewrite_priority;
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_bottleneck_refinement_tactic() {
    return std::make_unique<BottleneckRefinementTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
