#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

class ScatterPrivatizationTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "ScatterPrivatization";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GatherScatter;
    }

    std::string explain_applied(const ExplainContext &ctx, int func_idx) const override {
        if (func_idx < 0 || static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (has_staging(spec, StagingKind::SelfWrapRoot) &&
            any_stage(node, [](const StageAnalysis &sa) { return sa.algebra.scatter.has_value(); })) {
            return "Privatizes scatter updates into a per-task local buffer before writing back to root.";
        }
        return {};
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        for (const FuncNode &node : ctx.dag.nodes) {
            if (node.is_output || is_extern_func(node)) {
                continue;
            }
            const FuncScheduleSpec *spec = base_tree.find_func(node.name);
            if (!spec || spec->placement != PlacementKind::ComputeRoot ||
                spec->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            if (spec->stages.empty() ||
                !any_stage(node, [](const StageAnalysis &sa) { return sa.algebra.scatter.has_value(); }) ||
                has_staging(*spec, StagingKind::SelfWrapRoot)) {
                continue;
            }

            // On GPU, `SelfWrapRoot` wraps `node` inside a single `GPUBlock` loop of its wrapper,
            // which is only legal when `node` has <= 2 spatial dims (no extra `GPUBlock` loops on
            // outer z/channel dims like 4D `bilateral_grid` histogram).
            if (ctx.hw_model.caps.is_gpu && node.root_bounds.size() > 2) {
                continue;
            }
            const SimulatedStage sim = simulate_stage_loops(node, ctx.trace, spec->stages[0]);
            if (!sim.valid || sim.inner_to_outer.empty()) {
                continue;
            }
            std::string outer_var;
            for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                const auto a = sim.inner_to_outer[k].annotation;
                if (a == LoopAnnotation::Parallel || a == LoopAnnotation::GPUBlock) {
                    outer_var = sim.inner_to_outer[k].var;
                    break;
                }
            }
            if (outer_var.empty()) {
                continue;
            }
            const MemoryType mem = ctx.hw_model.caps.is_gpu ? MemoryType::GPUShared : MemoryType::Stack;
            const int vlanes = natural_vector_lanes(node, ctx.hw_model.raw_profile);
            ScheduleTree cand = base_tree;
            if (self_wrap_scatter(cand, ctx.dag, node.topo_index, outer_var, mem, vlanes)) {
                emit_move(out, std::string(name()), node.name, cand, node.subgraph_id,
                          {node.name}, ctx.tuning.tactics.scatter_privatization_priority,
                          "privatized scatter updates per " + outer_var + " in " +
                              (ctx.hw_model.caps.is_gpu ? std::string("GPUShared") : std::string("Stack")) +
                              " via SelfWrapRoot",
                          ScheduleLock::Placement | ScheduleLock::Storage);

                // On CPU, if this scatter reads a cheap shared `ComputeRoot` producer (e.g.
                // shared luma feeding both a row-histogram scatter and later stages), also propose
                // staging a per-row Stack `SplitCone` clone inside the scatter's update loop and
                // inlining the base producer to eliminate the full-image DRAM round trip.
                if (!ctx.hw_model.caps.is_gpu && spec->stages.size() >= 2 && node.root_bounds.size() >= 2) {
                    std::string row_var;
                    const SimulatedStage usim = simulate_stage_loops(node, ctx.trace, spec->stages[1]);
                    if (usim.valid) {
                        for (int k = static_cast<int>(usim.inner_to_outer.size()) - 1; k >= 0; --k) {
                            if (!usim.inner_to_outer[static_cast<size_t>(k)].is_rvar) {
                                row_var = usim.inner_to_outer[static_cast<size_t>(k)].var;
                                break;
                            }
                        }
                    }
                    if (!row_var.empty()) {
                        const uint64_t stack_cap =
                            ctx.hw_model.memory.effective_budget(MemoryTierId::CPUStack, 16384);
                        ScheduleTree cone_cand = cand;
                        bool any_cone = false;
                        std::set<std::string> mutated = {node.name};
                        for (const std::string &pname : node.producers) {
                            const FuncNode *pnode = ctx.dag.find_node(pname);
                            const FuncScheduleSpec *pspec = pnode ? cone_cand.find_func(pname) : nullptr;
                            if (!pnode || !pspec || pnode->is_output || is_extern_func(*pnode) ||
                                num_func_stages(*pnode) != 1 || pnode->consumers.size() < 2 ||
                                pspec->placement != PlacementKind::ComputeRoot ||
                                pspec->has_lock(ScheduleLock::Placement) ||
                                has_staging(*pspec, StagingKind::SplitCone) ||
                                total_node_alu_ops(*pnode) > ctx.tuning.grammar.max_inlined_ast_ops) {
                                continue;
                            }
                            const auto ufp =
                                compute_loop_footprint(node, ctx.trace, spec->stages[1], row_var);
                            if (!ufp.has_value()) {
                                continue;
                            }
                            const std::vector<int64_t> pbox =
                                compute_exact_producer_box_extents(ctx.dag, *pnode, node, ufp->pure_box);
                            const uint64_t pbytes = compute_box_bytes(*pnode, pbox);
                            if (pbytes == 0 || pbytes > stack_cap) {
                                continue;
                            }
                            const int p_vl = (std::max)(8, natural_vector_lanes(*pnode, ctx.hw_model.raw_profile));
                            if (split_clone_cone(cone_cand, ctx.dag, pnode->topo_index, {node.name},
                                                 node.name, row_var, /*store_var=*/{}, MemoryType::Stack,
                                                 p_vl, /*hoist=*/false) &&
                                inline_func(cone_cand, ctx.dag, pnode->topo_index)) {
                                any_cone = true;
                                mutated.insert(pnode->name);
                            }
                        }
                        if (any_cone) {
                            emit_move(out, std::string(name()), node.name, std::move(cone_cand),
                                      node.subgraph_id, std::move(mutated),
                                      ctx.tuning.tactics.scatter_privatization_priority,
                                      "privatized scatter updates in Stack via SelfWrapRoot with per-row Stack SplitCone producer clone",
                                      ScheduleLock::Placement | ScheduleLock::Storage);
                        }
                    }
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_scatter_privatization_tactic() {
    return std::make_unique<ScatterPrivatizationTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
