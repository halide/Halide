#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"

#include <algorithm>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Applies explicit power-of-two `fold_storage` (and optional `async_producer` overlap) to
// CPU `StoreAtComputeAt` stencil producers whose sliding axis is not yet explicitly folded.
class SlidingRingFoldTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "SlidingRingFold";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::MemoryBound;
    }

    std::string diagnose_missed(const ExplainContext &ctx, int func_idx) const override {
        if (ctx.hw_model.caps.is_gpu || func_idx < 0 ||
            static_cast<size_t>(func_idx) >= ctx.dag.nodes.size() ||
            static_cast<size_t>(func_idx) >= ctx.tree.funcs.size()) {
            return {};
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(func_idx)];
        const FuncScheduleSpec &spec = ctx.tree.funcs[static_cast<size_t>(func_idx)];
        if (node.is_output || is_extern_func(node) ||
            spec.placement != PlacementKind::StoreAtComputeAt || spec.fold_storage.has_value() ||
            node.root_bounds.size() < 2) {
            return {};
        }
        const int64_t span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
        if (span_y >= 2 && span_y <= ctx.tuning.tactics.max_sliding_span_y &&
            node.root_bounds[1].extent_est >= 32) {
            return "sliding window along " + node.root_bounds[1].var +
                   " has no explicit fold_storage; a power-of-two ring buffer bounds its L1/L2 footprint.";
        }
        return {};
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        if (ctx.hw_model.caps.is_gpu) {
            return;
        }
        const double prio = ctx.tuning.tactics.local_rewrite_priority;
        for (const FuncNode &node : ctx.dag.nodes) {
            if (node.is_output || is_extern_func(node) || node.root_bounds.size() < 2) {
                continue;
            }
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig || orig->placement != PlacementKind::StoreAtComputeAt ||
                orig->has_lock(ScheduleLock::Storage)) {
                continue;
            }
            int64_t span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
            if (const FuncNode *hnode = ctx.dag.find_node(orig->compute_at_func)) {
                const FuncScheduleSpec *hspec = base_tree.find_func(hnode->name);
                if (hspec && !hspec->stages.empty()) {
                    if (const auto inner_fp = compute_loop_footprint(
                            *hnode, ctx.trace, hspec->stages[0], orig->compute_at_var)) {
                        const std::vector<int64_t> hybox =
                            compute_exact_producer_box_extents(ctx.dag, node, *hnode, inner_fp->pure_box);
                        if (hybox.size() >= 2) {
                            span_y = (std::max)(span_y, hybox[1]);
                        }
                    }
                }
            }
            if (span_y < ctx.tuning.tactics.min_sliding_span_y ||
                span_y > ctx.tuning.tactics.max_sliding_span_y) {
                continue;
            }
            int fold_f = 2;
            while (fold_f < span_y + 1 && fold_f < ctx.tuning.tactics.max_sliding_fold) {
                fold_f *= 2;
            }
            if (fold_f < span_y + 1 || node.root_bounds[1].extent_est <= fold_f * 2) {
                continue;
            }
            if (!orig->fold_storage.has_value()) {
                ScheduleTree cand = base_tree;
                if (attach_sliding_ring(cand, ctx.dag, node.topo_index,
                                        orig->store_at_func.empty() ? orig->compute_at_func : orig->store_at_func,
                                        orig->store_at_var, orig->compute_at_var,
                                        node.root_bounds[1].var, fold_f)) {
                    emit_move(out, std::string(name()), node.name, cand,
                              node.subgraph_id, {node.name}, prio,
                              "folded sliding ring along " + node.root_bounds[1].var + " to " +
                                  std::to_string(fold_f) + " rows to cap L1/L2 working set",
                              ScheduleLock::Storage);
                    if (ctx.tuning.grammar.enable_cpu_async &&
                        ctx.hw_model.caps.supports_cpu_threads && node.stages.size() == 1) {
                        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                            fs->hoist_storage = false;
                            fs->async_producer = true;
                            emit_move(out, std::string(name()), node.name, std::move(cand),
                                      node.subgraph_id, {node.name}, prio,
                                      "folded sliding ring along " + node.root_bounds[1].var +
                                          " with async() producer-consumer overlap",
                                      ScheduleLock::Placement | ScheduleLock::Storage);
                        }
                    }
                }
            } else if (!orig->async_producer && ctx.tuning.grammar.enable_cpu_async &&
                       ctx.hw_model.caps.supports_cpu_threads && node.stages.size() == 1) {
                ScheduleTree cand = base_tree;
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->hoist_storage = false;
                    fs->async_producer = true;
                    emit_move(out, std::string(name()), node.name, std::move(cand),
                              node.subgraph_id, {node.name}, prio,
                              "enabled async() producer-consumer overlap on folded sliding ring",
                              ScheduleLock::Placement);
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_sliding_ring_fold_tactic() {
    return std::make_unique<SlidingRingFoldTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
