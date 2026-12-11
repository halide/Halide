#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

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

struct BranchTarget {
    std::string direct_caller;
    int host_idx = -1;
    std::string outer_var;
    std::string inner_var;
};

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
            inline_func(cand, dag, static_cast<int>(ui));
        }
    }
    for (size_t bi = 1; bi < branches.size(); ++bi) {
        const BranchTarget &br = branches[bi];
        const std::string comp_v = (!is_gpu && !br.inner_var.empty()) ? br.inner_var : br.outer_var;
        const std::string store_v = (!is_gpu && !br.inner_var.empty()) ? br.outer_var : std::string{};
        const MemoryType mem = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
        if (split_clone_cone(cand, dag, pnode.topo_index, {br.direct_caller},
                             dag.nodes[br.host_idx].name, comp_v, store_v,
                             mem, v_lanes, /*hoist=*/!is_gpu || !br.inner_var.empty())) {
            if (FuncScheduleSpec *fs = cand.find_func(pnode.name); fs != nullptr && !fs->stagings.empty()) {
                fs->stagings.back().bx = ttune.clone_block_x;
                fs->stagings.back().by = ttune.clone_block_y;
            }
            mutated.insert(dag.nodes[br.host_idx].name);
        }
    }
    return cand;
}

void place_primary_clone(ScheduleTree &cand,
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
    const MemoryType mem = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
    if (prim_dc_fused_in_host) {
        attach_compute_at(cand, dag, pnode.topo_index, dag.nodes[prim.host_idx].name,
                          prim_dc_spec.compute_at_var, mem, /*hoist=*/!is_gpu);
    } else if (!is_gpu && !prim.inner_var.empty()) {
        attach_sliding_ring(cand, dag, pnode.topo_index, dag.nodes[prim.host_idx].name,
                            prim.outer_var, prim.inner_var, "", 0);
    } else {
        attach_compute_at(cand, dag, pnode.topo_index, dag.nodes[prim.host_idx].name,
                          prim.outer_var, mem, /*hoist=*/!is_gpu);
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
        if (tile_and_order_stage(cand, dag, pnode.topo_index, std::move(clean_st))) {
            if (FuncScheduleSpec *fs = cand.find_func(pnode.name)) {
                fs->tile_x = v_lanes;
                fs->tile_y = 1;
                fs->unroll_factor = 1;
            }
        }
    }
    if (FuncScheduleSpec *fs = cand.find_func(pnode.name)) {
        fs->est_roofline_ns *= ttune.soft_cut_clone_roofline_scale;
    }
}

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

class SoftCutCloneTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "CloneSoftCut";
    }
    uint32_t triggers() const override {
        return TacticTrigger::MemoryBound | TacticTrigger::LaunchBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const GrammarConfig &gtune = ctx.tuning.grammar;
        const TacticsConfig &ttune = ctx.tuning.tactics;
        if (gtune.clone_in_max_consumers < 2) {
            return;
        }
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const HardwareProfile &hw = ctx.hw_model.raw_profile;
        const double ridge = (std::max)(1.0, hw.memory_system.ridge_point_flops_per_byte);

        for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
            if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &focus_node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
            const FuncScheduleSpec *cur_spec = base_tree.find_func(focus_node.name);
            if (cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::Placement)) {
                continue;
            }

            for (int p_idx : collect_clone_candidates(ctx.dag, focus_node)) {
                if (p_idx < 0 || p_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                    continue;
                }
                const FuncNode &pnode = ctx.dag.nodes[p_idx];
                int64_t alu_ops = 0;
                double rhs_dram = 0.0;
                if (!is_soft_cut_eligible_for_cloning(base_tree, ctx.dag, pnode, gtune, ridge, alu_ops, rhs_dram)) {
                    continue;
                }
                std::vector<BranchTarget> branches;
                if (!resolve_branch_targets(base_tree, ctx.dag, pnode, is_gpu, branches)) {
                    continue;
                }

                std::set<std::string> mutated = {pnode.name};
                const int v_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, hw);
                ScheduleTree cand =
                    build_clone_cone_tree(base_tree, ctx.dag, pnode, branches, is_gpu, v_lanes, ttune, mutated);
                const BranchTarget &prim = branches[0];
                const FuncNode &prim_dc = *ctx.dag.find_node(prim.direct_caller);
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
                        if (inline_func(inline_cand, ctx.dag, pnode.topo_index)) {
                            if (FuncScheduleSpec *ifs = inline_cand.find_func(pnode.name)) {
                                ifs->est_roofline_ns *= ttune.soft_cut_inline_roofline_scale;
                            }
                            emit_move(out, "CloneSoftCutInline", pnode.name, std::move(inline_cand),
                                      ctx.dag.nodes[prim.host_idx].subgraph_id, mutated,
                                      ttune.soft_cut_inline_priority,
                                      "cloned secondary consumer branches and inlined primary branch to eliminate root buffer",
                                      ScheduleLock::Placement | ScheduleLock::Stages);
                        }
                    }
                }

                place_primary_clone(cand, base_tree, ctx.dag, pnode, prim, is_gpu, v_lanes, ttune);
                mutated.insert(ctx.dag.nodes[prim.host_idx].name);
                emit_move(out, "CloneSoftCut", pnode.name, std::move(cand),
                          ctx.dag.nodes[prim.host_idx].subgraph_id, std::move(mutated),
                          ttune.soft_cut_clone_priority,
                          "dissolved multi-consumer soft cut via clone_in so each branch computes locally",
                          ScheduleLock::Placement | ScheduleLock::Stages);
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_soft_cut_clone_tactic() {
    return std::make_unique<SoftCutCloneTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
