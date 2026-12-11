#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "util/Format.h"

#include <set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

class GatherSplitConeTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "GatherSplitCone";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::GatherScatter;
    }

    std::string diagnose_missed(const ExplainContext &ctx, int func_idx) const override {
        return sparse_gather_diagnostic(ctx, func_idx);
    }

    static std::vector<const FuncNode *> find_gather_consumers(
        const FuncGraphInfo &dag,
        const FuncNode &pnode,
        const std::set<std::pair<std::string, std::string>> &sparse_gather_edges) {
        std::vector<int64_t> prod_exts;
        prod_exts.reserve(pnode.root_bounds.size());
        for (const DimBound &db : pnode.root_bounds) {
            prod_exts.push_back(db.extent_est);
        }

        std::vector<const FuncNode *> result;
        for (const std::string &cname : pnode.consumers) {
            const FuncNode *cn = dag.find_node(cname);
            if (!cn) {
                continue;
            }
            bool edge_gathers = sparse_gather_edges.count({pnode.name, cn->name}) > 0;
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name != pnode.name) {
                    continue;
                }
                if (ef.has_data_dependent_gather) {
                    edge_gathers = true;
                    break;
                }
                for (size_t d = 0; d < ef.relation.dims.size() && d < prod_exts.size(); ++d) {
                    if (ef.relation.dims[d].is_data_dependent() &&
                        ef.relation.dims[d].distinct_exprs > 0 &&
                        ef.relation.dims[d].distinct_exprs < prod_exts[d]) {
                        edge_gathers = true;
                        break;
                    }
                }
                if (edge_gathers) {
                    break;
                }
            }
            if (edge_gathers) {
                result.push_back(cn);
            }
        }
        return result;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const std::vector<int> sink = resolve_group_sinks(ctx.dag, base_tree);
        const PipelineWork pwork = compute_pipeline_work(ctx.dag);
        std::set<std::pair<std::string, std::string>> sparse_gather_edges;
        for (const GatherWork &gw : pwork.gathers) {
            if (gw.points_if_recomputed < gw.points_at_root) {
                sparse_gather_edges.emplace(gw.producer, gw.consumer);
            }
        }

        for (const FuncNode &pnode : ctx.dag.nodes) {
            if (pnode.is_output || is_extern_func(pnode) || num_func_stages(pnode) != 1) {
                continue;
            }
            const FuncScheduleSpec *orig_ps = base_tree.find_func(pnode.name);
            if (!orig_ps || orig_ps->placement != PlacementKind::ComputeRoot ||
                orig_ps->has_lock(ScheduleLock::Placement) ||
                has_staging(*orig_ps, StagingKind::SplitCone)) {
                continue;
            }

            const std::vector<const FuncNode *> gather_direct_consumers =
                find_gather_consumers(ctx.dag, pnode, sparse_gather_edges);
            if (!gather_direct_consumers.empty()) {
                if (gather_direct_consumers.size() == pnode.consumers.size()) {
                    ScheduleTree inl_g = base_tree;
                    if (inline_func(inl_g, ctx.dag, pnode.topo_index)) {
                        emit_move(out, std::string(name()), pnode.name, std::move(inl_g), pnode.subgraph_id,
                                  {pnode.name}, ctx.tuning.tactics.gather_inline_priority,
                                  "inlined sparsely gathered producer so only indexed points are evaluated",
                                  ScheduleLock::Placement | ScheduleLock::Stages);
                    }
                    continue;
                }

                if (pnode.consumers.size() >= 2) {
                    ScheduleTree clone_cand = base_tree;
                    bool added_clone = false;
                    std::vector<std::string> cloned_for;
                    const int vlanes = is_gpu ? 1 : natural_vector_lanes(pnode, ctx.hw_model.raw_profile);
                    for (const FuncNode *gcons : gather_direct_consumers) {
                        const int h_idx =
                            (gcons->topo_index >= 0 && gcons->topo_index < static_cast<int>(sink.size())) ?
                                sink[static_cast<size_t>(gcons->topo_index)] :
                                -1;
                        if (h_idx < 0 || h_idx == pnode.topo_index) {
                            continue;
                        }
                        const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(h_idx)];
                        std::string outer_var;
                        std::string inner_var;
                        if (!find_root_host_anchors(hnode, ctx.trace, base_tree, is_gpu, &outer_var, &inner_var)) {
                            continue;
                        }
                        const std::string comp_v = (!is_gpu && !inner_var.empty()) ? inner_var : outer_var;
                        const std::string store_v = (!is_gpu && !inner_var.empty()) ? outer_var : std::string{};
                        const MemoryType mem = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
                        if (split_clone_cone(clone_cand, ctx.dag, pnode.topo_index,
                                             {gcons->name}, hnode.name, comp_v, store_v,
                                             mem, vlanes, /*hoist=*/!is_gpu)) {
                            added_clone = true;
                            cloned_for.push_back(gcons->name);
                        }
                    }
                    if (added_clone) {
                        emit_move(out, std::string(name()), pnode.name, std::move(clone_cand), pnode.subgraph_id,
                                  {pnode.name}, ctx.tuning.tactics.gather_split_cone_priority,
                                  "cloned sparse-gather consumer path (" + join_strings(cloned_for, ", ") +
                                      ") via clone_in to avoid evaluating unused producer points",
                                  ScheduleLock::Placement);
                    }
                }
                continue;
            }

            // Disjoint-consumer cheap producer cone split: when a cheap 1-stage producer feeds
            // multiple consumers in distinct subgraphs (e.g. shared luma feeding both a scatter
            // histogram and the final output), stage a per-scanline Stack/GPUShared clone for
            // each scatter/reduction consumer and inline the base producer for remaining consumers.
            const int64_t alu = total_node_alu_ops(pnode);
            if (!is_gpu && pnode.consumers.size() >= 2 && alu <= ctx.tuning.grammar.max_inlined_ast_ops) {
                std::vector<const FuncNode *> scatter_or_red;
                std::set<int> consumer_sgs;
                for (const std::string &cname : pnode.consumers) {
                    const FuncNode *cn = ctx.dag.find_node(cname);
                    if (!cn) {
                        continue;
                    }
                    consumer_sgs.insert(cn->subgraph_id);
                    const bool is_sc_or_red = any_stage(*cn, [](const StageAnalysis &sa) {
                        return sa.has_scatter_store || !sa.rvars.empty();
                    });
                    if (is_sc_or_red) {
                        scatter_or_red.push_back(cn);
                    }
                }
                if (consumer_sgs.size() >= 2 && !scatter_or_red.empty()) {
                    const uint64_t stack_budget = ctx.hw_model.memory.effective_budget(
                        MemoryTierId::CPUStack, 16384);
                    const int vlanes = (std::max)(8, natural_vector_lanes(pnode, ctx.hw_model.raw_profile));
                    ScheduleTree cone_cand = base_tree;
                    bool added = false;
                    std::set<std::string> mutated = {pnode.name};
                    for (const FuncNode *sc : scatter_or_red) {
                        const int h_idx =
                            (sc->topo_index >= 0 && sc->topo_index < static_cast<int>(sink.size())) ?
                                sink[static_cast<size_t>(sc->topo_index)] :
                                -1;
                        if (h_idx < 0 || h_idx == pnode.topo_index) {
                            continue;
                        }
                        const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(h_idx)];
                        std::string outer_var;
                        std::string inner_var;
                        if (!find_root_host_anchors(hnode, ctx.trace, base_tree, /*is_gpu=*/false, &outer_var, &inner_var)) {
                            continue;
                        }
                        std::string comp_v = !inner_var.empty() ? inner_var : outer_var;
                        // For scatter hosts (`hist_rows`), stage the clone at the update stage's
                        // outer pure row loop (`y`) so it lives inside the scatter's per-row pass.
                        const bool host_is_scatter = any_stage(hnode, [](const StageAnalysis &sa) {
                            return sa.has_scatter_store;
                        });
                        if (host_is_scatter && hnode.root_bounds.size() >= 2) {
                            const FuncScheduleSpec &hspec = base_tree.funcs[static_cast<size_t>(h_idx)];
                            if (hspec.stages.size() >= 2) {
                                const SimulatedStage usim =
                                    simulate_stage_loops(hnode, ctx.trace, hspec.stages[1]);
                                if (usim.valid && !usim.inner_to_outer.empty()) {
                                    for (int k = static_cast<int>(usim.inner_to_outer.size()) - 1; k >= 0; --k) {
                                        if (!usim.inner_to_outer[static_cast<size_t>(k)].is_rvar) {
                                            comp_v = usim.inner_to_outer[static_cast<size_t>(k)].var;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        const FuncScheduleSpec &hspec = base_tree.funcs[static_cast<size_t>(h_idx)];
                        if (hspec.stages.empty()) {
                            continue;
                        }
                        const StageScheduleSpec &anchor_stage =
                            (host_is_scatter && hspec.stages.size() >= 2) ? hspec.stages[1] : hspec.stages[0];
                        const auto fp = compute_loop_footprint(hnode, ctx.trace, anchor_stage, comp_v);
                        if (!fp.has_value()) {
                            continue;
                        }
                        const std::vector<int64_t> pbox =
                            compute_exact_producer_box_extents(ctx.dag, pnode, hnode, fp->pure_box);
                        const uint64_t b = compute_box_bytes(pnode, pbox);
                        const MemoryType mem = (b > 0 && b <= stack_budget) ? MemoryType::Stack : MemoryType::Auto;
                        if (split_clone_cone(cone_cand, ctx.dag, pnode.topo_index, {sc->name},
                                             hnode.name, comp_v, /*store_var=*/{}, mem, vlanes,
                                             /*hoist=*/mem != MemoryType::Stack)) {
                            added = true;
                            mutated.insert(hnode.name);
                        }
                    }
                    if (added && inline_func(cone_cand, ctx.dag, pnode.topo_index)) {
                        emit_move(out, std::string(name()), pnode.name, std::move(cone_cand), pnode.subgraph_id,
                                  std::move(mutated), ctx.tuning.tactics.gather_split_cone_priority,
                                  "split disjoint consumer cones via clone_in into local Stack buffers and inlined base producer",
                                  ScheduleLock::Placement | ScheduleLock::Storage);
                    }
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_gather_split_cone_tactic() {
    return std::make_unique<GatherSplitConeTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
