#include "RuleLegality.h"

#include "RuleReduction.h"
#include "RuleTiling.h"

#include <algorithm>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

namespace {

bool has_transitive_path(const DAGInfo &dag, int src_idx, int dst_idx) {
    if (src_idx == dst_idx) {
        return true;
    }
    std::vector<uint8_t> visited(dag.nodes.size(), 0);
    std::vector<int> stack = {src_idx};
    visited[src_idx] = 1;
    while (!stack.empty()) {
        int u = stack.back();
        stack.pop_back();
        for (const std::string &cname : dag.nodes[u].consumers) {
            const FuncNode *cn = dag.find_node(cname);
            if (!cn) {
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

}  // namespace

void try_apply_sibling_compute_with(ScheduleTree &tree,
                                    const DAGInfo &dag,
                                    const TraceReport *trace,
                                    const Subgraph &sg) {
    std::set<std::string> has_child_computed_at;
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (fs.placement == PlacementKind::ComputeAt || fs.placement == PlacementKind::StoreAtComputeAt) {
            has_child_computed_at.insert(fs.compute_at_func);
            if (!fs.store_at_func.empty()) {
                has_child_computed_at.insert(fs.store_at_func);
            }
        }
    }

    std::set<int> already_paired;
    for (size_t i = 0; i < sg.func_indices.size(); ++i) {
        int idx_a = sg.func_indices[i];
        if (already_paired.count(idx_a)) {
            continue;
        }
        const FuncNode &na = dag.nodes[idx_a];
        const FuncScheduleSpec &sa = tree.funcs[idx_a];
        if (na.is_output || is_extern_func(na) || num_func_stages(na) != 1 ||
            sa.stages.size() != 1 || has_child_computed_at.count(na.name) ||
            (sa.placement != PlacementKind::ComputeRoot && sa.placement != PlacementKind::ComputeAt)) {
            continue;
        }

        for (size_t j = i + 1; j < sg.func_indices.size(); ++j) {
            int idx_b = sg.func_indices[j];
            if (already_paired.count(idx_b)) {
                continue;
            }
            const FuncNode &nb = dag.nodes[idx_b];
            const FuncScheduleSpec &sb = tree.funcs[idx_b];
            if (nb.is_output || is_extern_func(nb) || num_func_stages(nb) != 1 ||
                sb.stages.size() != 1 || has_child_computed_at.count(nb.name)) {
                continue;
            }
            if (sa.placement != sb.placement ||
                sa.compute_at_func != sb.compute_at_func ||
                sa.compute_at_var != sb.compute_at_var) {
                continue;
            }
            if (has_transitive_path(dag, idx_a, idx_b) || has_transitive_path(dag, idx_b, idx_a)) {
                continue;
            }

            // Require at least one shared producer so loop fusion improves cache locality.
            bool shares_producer = false;
            for (const std::string &pa : na.producers) {
                if (std::find(nb.producers.begin(), nb.producers.end(), pa) != nb.producers.end()) {
                    shares_producer = true;
                    break;
                }
            }
            if (!shares_producer) {
                continue;
            }

            // Require identical effective read sites so fused group is never partially skipped.
            if (sa.placement == PlacementKind::ComputeAt) {
                auto sites_a = collect_effective_read_sites(dag, tree, idx_a);
                auto sites_b = collect_effective_read_sites(dag, tree, idx_b);
                if (sites_a != sites_b || sites_a.empty()) {
                    continue;
                }
            }

            // Require identical split factors and simulated loop nests.
            const StageScheduleSpec &sta = sa.stages[0];
            const StageScheduleSpec &stb = sb.stages[0];
            if (sta.splits.size() != stb.splits.size() || sta.fuses.size() != stb.fuses.size()) {
                continue;
            }
            bool splits_match = true;
            for (size_t k = 0; k < sta.splits.size(); ++k) {
                if (sta.splits[k].old_var != stb.splits[k].old_var ||
                    sta.splits[k].outer_var != stb.splits[k].outer_var ||
                    sta.splits[k].inner_var != stb.splits[k].inner_var ||
                    sta.splits[k].factor != stb.splits[k].factor) {
                    splits_match = false;
                    break;
                }
            }
            if (!splits_match) {
                continue;
            }

            SimulatedStage sim_a = simulate_stage_loops(na, trace, sta);
            SimulatedStage sim_b = simulate_stage_loops(nb, trace, stb);
            if (!sim_a.valid || !sim_b.valid ||
                sim_a.inner_to_outer.size() != sim_b.inner_to_outer.size() ||
                sim_a.inner_to_outer.size() < 2) {
                continue;
            }
            bool loops_identical = true;
            for (size_t k = 0; k < sim_a.inner_to_outer.size(); ++k) {
                if (sim_a.inner_to_outer[k].var != sim_b.inner_to_outer[k].var ||
                    sim_a.inner_to_outer[k].annotation != sim_b.inner_to_outer[k].annotation ||
                    sim_a.inner_to_outer[k].is_rvar != sim_b.inner_to_outer[k].is_rvar) {
                    loops_identical = false;
                    break;
                }
            }
            if (!loops_identical) {
                continue;
            }

            // Fuse down to the loop just outside the innermost vectorized loop.
            const std::string &fuse_at_var = sim_a.inner_to_outer[1].var;
            tree.funcs[idx_a].compute_with_func = nb.name;
            tree.funcs[idx_a].compute_with_var = fuse_at_var;
            tree.funcs[idx_a].compute_with_align = LoopAlignStrategy::Auto;
            already_paired.insert(idx_a);
            already_paired.insert(idx_b);
            break;
        }
    }
}

// Builds a guaranteed-legal standalone ComputeRoot schedule for a single FuncNode.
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
    cpu_base.tx_mult = 1;
    cpu_base.unroll_x = 1;
    cpu_base.ty = 32;
    cpu_base.unroll_y = false;
    cpu_base.fuse_outer_parallel = false;
    cpu_base.interleave_channels = false;
    cpu_base.placement_mode = SubgraphPlacementMode::BaselineRoot;
    cpu_base.rdom_strategy = RDomStrategy::RegisterAccum;

    GPUCandidateConfig gpu_base;
    gpu_base.bx = 16;
    gpu_base.by = 16;
    gpu_base.coarsen_x = 1;
    gpu_base.coarsen_y = 1;
    gpu_base.placement_mode = SubgraphPlacementMode::BaselineRoot;
    gpu_base.rdom_strategy = RDomStrategy::RegisterAccum;

    apply_rule2_canonical_tiling(spec, node, trace, target, hw, cpu_base, gpu_base, gtune);
    apply_rule3_rdom_decomposition(spec, node, trace, target, hw, cpu_base, gpu_base);
    return spec;
}

// -----------------------------------------------------------------------------
// Rule 4: Hardware Binding & Whole-Pipeline Halide Legality Verifier
// -----------------------------------------------------------------------------
void apply_rule4_hardware_binding_and_legality(ScheduleTree &tree,
                                               const DAGInfo &dag,
                                               const TraceReport *trace,
                                               const Target &target,
                                               const HardwareProfile &hw,
                                               const GrammarTuningConfig &gtune) {
    const int n_funcs = static_cast<int>(dag.nodes.size());
    tree.funcs.resize(n_funcs);

    for (int i = 0; i < n_funcs; ++i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        spec.func_index = i;
        spec.func_name = node.name;

        if (is_extern_func(node)) {
            spec = FuncScheduleSpec{};
            spec.func_index = i;
            spec.func_name = node.name;
            spec.placement = PlacementKind::ComputeRoot;
            continue;
        }

        if ((node.is_output || node.is_structural_cut) &&
            spec.placement != PlacementKind::ComputeRoot) {
            spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
            continue;
        }

        if (spec.placement == PlacementKind::ComputeInline) {
            if (!can_inline_func(node)) {
                spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
            } else {
                spec.stages.clear();
                spec.compute_at_func.clear();
                spec.compute_at_var.clear();
                spec.store_at_func.clear();
                spec.store_at_var.clear();
                spec.hoist_storage = false;
                spec.memory_type = MemoryType::Auto;
                spec.storage_order.clear();
                spec.align_dim_var.clear();
                spec.align_modulus = 0;
                spec.fold_storage = std::nullopt;
                spec.compute_with_func.clear();
                spec.compute_with_var.clear();
                spec.tile_x = 1;
                spec.tile_y = 1;
                spec.unroll_factor = 1;
            }
            continue;
        }

        // Output Funcs own external buffers: never mutate storage layout/type/alignment/folding.
        if (node.is_output) {
            spec.hoist_storage = false;
            spec.memory_type = MemoryType::Auto;
            spec.storage_order.clear();
            spec.align_dim_var.clear();
            spec.align_modulus = 0;
            spec.fold_storage = std::nullopt;
        }

        if (spec.placement == PlacementKind::ComputeRoot) {
            spec.compute_at_func.clear();
            spec.compute_at_var.clear();
            spec.store_at_func.clear();
            spec.store_at_var.clear();
            spec.hoist_storage = false;
            spec.fold_storage = std::nullopt;
            if (spec.memory_type == MemoryType::GPUShared || spec.memory_type == MemoryType::Stack) {
                spec.memory_type = MemoryType::Auto;
            }
        }

        // Canonicalize degenerate StoreAtComputeAt at identical loop var to ComputeAt.
        if (spec.placement == PlacementKind::StoreAtComputeAt &&
            spec.store_at_func == spec.compute_at_func &&
            spec.store_at_var == spec.compute_at_var) {
            spec.placement = PlacementKind::ComputeAt;
            spec.store_at_func.clear();
            spec.store_at_var.clear();
        }

        // Validate storage_order and align_dim_var against actual pure args.
        std::vector<std::string> p_args = get_pure_storage_args(node);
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

    // Reverse-topological simulation & exact LCP scope verification.
    std::vector<std::vector<std::vector<ScopeEntry>>> stage_scopes(n_funcs);
    for (int i = n_funcs - 1; i >= 0; --i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        if (is_extern_func(node) || spec.placement == PlacementKind::ComputeInline) {
            continue;
        }

        std::vector<ScopeEntry> enclosing_prefix;
        bool placement_ok = true;

        if (spec.placement == PlacementKind::ComputeAt ||
            spec.placement == PlacementKind::StoreAtComputeAt) {
            auto read_sites = collect_effective_read_sites(dag, tree, i);
            if (read_sites.empty()) {
                placement_ok = false;
            } else {
                std::vector<std::vector<ScopeEntry>> paths;
                for (const auto &[c_idx, c_st] : read_sites) {
                    if (c_idx < 0 || c_idx >= n_funcs || is_extern_func(dag.nodes[c_idx]) ||
                        c_st < 0 || c_st >= static_cast<int>(stage_scopes[c_idx].size())) {
                        placement_ok = false;
                        break;
                    }
                    paths.push_back(stage_scopes[c_idx][c_st]);
                }
                if (placement_ok) {
                    std::vector<ScopeEntry> lcp = longest_common_scope_prefix(paths);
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
                        placement_ok = false;
                    } else if (spec.placement == PlacementKind::StoreAtComputeAt) {
                        if (spec.store_at_func != spec.compute_at_func ||
                            store_pos < 0 || store_pos >= comp_pos) {
                            placement_ok = false;
                        } else {
                            for (int k = store_pos + 1; k <= comp_pos; ++k) {
                                if (is_parallel_like_annotation(lcp[k].annotation)) {
                                    placement_ok = false;
                                    break;
                                }
                            }
                        }
                    }

                    // Check GPU nesting legality on ComputeAt producers.
                    if (placement_ok && target.has_gpu_feature()) {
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
                        if (inside_gpu_thread && spec.memory_type == MemoryType::GPUShared) {
                            spec.memory_type = MemoryType::Auto;
                        }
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
                    }

                    // Never nest CPU Parallel inside an already-Parallel enclosing loop.
                    if (placement_ok && !target.has_gpu_feature()) {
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

                    if (placement_ok) {
                        enclosing_prefix.assign(lcp.begin(), lcp.begin() + comp_pos + 1);
                    }
                }
            }
        }

        if (!placement_ok) {
            spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
            enclosing_prefix.clear();
        }

        // Validate each stage schedule via exact simulation; repair any invalid stage.
        int n_st = num_func_stages(node);
        bool stages_ok = true;
        for (const StageScheduleSpec &st : spec.stages) {
            if (st.stage_index < 0 || st.stage_index >= n_st) {
                stages_ok = false;
                break;
            }
            SimulatedStage sim = simulate_stage_loops(node, trace, st);
            if (!sim.valid) {
                stages_ok = false;
                break;
            }
            // Check GPU 3-dim hardware caps and CPU outermost-parallel rule.
            int n_blocks = 0;
            int n_threads = 0;
            bool seen_cpu_par = false;
            for (const SimulatedLoop &sl : sim.inner_to_outer) {
                if (sl.annotation == LoopAnnotation::GPUBlock) {
                    ++n_blocks;
                } else if (sl.annotation == LoopAnnotation::GPUThread) {
                    ++n_threads;
                }
                if (!target.has_gpu_feature()) {
                    if (sl.annotation == LoopAnnotation::Parallel) {
                        seen_cpu_par = true;
                    } else if (seen_cpu_par) {
                        // A non-parallel loop sits outside a Parallel loop -> dispatch hazard.
                        stages_ok = false;
                        break;
                    }
                }
            }
            if (n_blocks > 3 || n_threads > 3) {
                stages_ok = false;
                break;
            }
        }

        if (!stages_ok) {
            spec = build_safe_root_func_spec(node, trace, target, hw, gtune);
            enclosing_prefix.clear();
        }

        spec.tile_x = (std::max)(1, spec.tile_x);
        spec.tile_y = (std::max)(1, spec.tile_y);
        spec.unroll_factor = (std::max)(1, spec.unroll_factor);

        stage_scopes[i].assign((std::max)(1, n_st), enclosing_prefix);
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
                    path.push_back({node.name, sim.inner_to_outer[k].var, sim.inner_to_outer[k].annotation});
                }
            }
            stage_scopes[i][s] = std::move(path);
        }
    }

    // Final verification of any compute_with pairs.
    for (int i = 0; i < n_funcs; ++i) {
        FuncScheduleSpec &sa = tree.funcs[i];
        if (sa.compute_with_func.empty()) {
            continue;
        }
        const FuncNode *nb = dag.find_node(sa.compute_with_func);
        bool ok = nb != nullptr && nb->topo_index != i;
        if (ok) {
            const FuncScheduleSpec &sb = tree.funcs[nb->topo_index];
            ok = (sa.placement == sb.placement &&
                  (sa.placement == PlacementKind::ComputeRoot ||
                   (sa.placement == PlacementKind::ComputeAt &&
                    sa.compute_at_func == sb.compute_at_func &&
                    sa.compute_at_var == sb.compute_at_var)) &&
                  sa.stages.size() == 1 && sb.stages.size() == 1);
            if (ok) {
                SimulatedStage sim_a = simulate_stage_loops(dag.nodes[i], trace, sa.stages[0]);
                SimulatedStage sim_b = simulate_stage_loops(*nb, trace, sb.stages[0]);
                ok = sim_a.valid && sim_b.valid &&
                     sim_a.inner_to_outer.size() == sim_b.inner_to_outer.size();
                int match_pos = -1;
                if (ok) {
                    for (int k = 0; k < static_cast<int>(sim_a.inner_to_outer.size()); ++k) {
                        if (sim_a.inner_to_outer[k].var == sa.compute_with_var) {
                            match_pos = k;
                        }
                        if (match_pos >= 0) {
                            if (sim_a.inner_to_outer[k].var != sim_b.inner_to_outer[k].var ||
                                sim_a.inner_to_outer[k].annotation != sim_b.inner_to_outer[k].annotation ||
                                sim_a.inner_to_outer[k].is_rvar != sim_b.inner_to_outer[k].is_rvar) {
                                ok = false;
                                break;
                            }
                        }
                    }
                    if (match_pos < 0) {
                        ok = false;
                    }
                }
            }
        }
        if (!ok) {
            sa.compute_with_func.clear();
            sa.compute_with_var.clear();
            sa.compute_with_align = LoopAlignStrategy::Auto;
        }
    }
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
