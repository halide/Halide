#include "tactics/TacticHelpers.h"

#include <set>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

class SpecializeGuardsTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "SpecializeGuards";
    }
    uint32_t triggers() const override {
        return TacticTrigger::ComputeBound | TacticTrigger::LaunchBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        ScheduleTree guarded = base_tree;
        if (!synthesize_guards(guarded, ctx.dag, ctx.tuning.grammar)) {
            return;
        }
        std::set<std::string> g_mut;
        int g_sg = 0;
        std::string first_fn;
        for (size_t i = 0; i < ctx.dag.nodes.size() && i < guarded.funcs.size(); ++i) {
            if (guarded.funcs[i].param_guards.size() != base_tree.funcs[i].param_guards.size()) {
                g_mut.insert(ctx.dag.nodes[i].name);
                g_sg = ctx.dag.nodes[i].subgraph_id;
                if (first_fn.empty()) {
                    first_fn = ctx.dag.nodes[i].name;
                }
            }
        }
        if (!g_mut.empty()) {
            emit_move(out, "SpecializeGuards", first_fn, std::move(guarded), g_sg, std::move(g_mut),
                      ctx.tuning.tactics.guard_synthesis_priority,
                      "attached fast-path .specialize() guards for expected runtime extents and strides",
                      ScheduleLock::Stages);
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_specialize_guards_tactic() {
    return std::make_unique<SpecializeGuardsTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
