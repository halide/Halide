#include "tactics/TacticHelpers.h"

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

class RecomputeOrStoreTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "RecomputeOrStore";
    }
    uint32_t triggers() const override {
        return TacticTrigger::GroupMerge | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        for (const FuncNode &node : ctx.dag.nodes) {
            if (!node.prefer_inline) {
                continue;
            }
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig || orig->placement == PlacementKind::ComputeInline ||
                orig->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            if (inline_func(cand, ctx.dag, node.topo_index)) {
                const double delta_ns = node.recompute_ns - node.materialize_ns;
                emit_move(out, std::string(name()), node.name, std::move(cand), node.subgraph_id,
                          {node.name}, delta_ns,
                          "inlined producer because recomputing is analytically cheaper than root materialization",
                          ScheduleLock::Placement | ScheduleLock::Stages);
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_recompute_or_store_tactic() {
    return std::make_unique<RecomputeOrStoreTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
