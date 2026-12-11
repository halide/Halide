#include "tactics/TacticHelpers.h"

#include "synthesis/Legality.h"

#include <set>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

class SiblingFusionTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "FuseSiblings";
    }
    uint32_t triggers() const override {
        return TacticTrigger::LaunchBound | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        for (const Subgraph &sg : ctx.dag.subgraphs) {
            ScheduleTree cand = base_tree;
            try_apply_sibling_compute_with(cand, ctx.dag, ctx.trace, sg);
            if (cand.structural_hash() == base_tree.structural_hash()) {
                continue;
            }
            std::set<std::string> mutated;
            std::string first_fn;
            for (size_t i = 0; i < cand.funcs.size(); ++i) {
                if (cand.funcs[i].compute_with_func != base_tree.funcs[i].compute_with_func) {
                    mutated.insert(cand.funcs[i].func_name);
                    if (first_fn.empty()) {
                        first_fn = cand.funcs[i].func_name;
                    }
                }
            }
            if (!mutated.empty()) {
                emit_move(out, "FuseSiblings", first_fn, std::move(cand), sg.id, std::move(mutated),
                          ctx.tuning.tactics.sibling_fusion_priority,
                          "fused sibling producer loops via compute_with to share input reads in one pass",
                          ScheduleLock::Placement);
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_sibling_fusion_tactic() {
    return std::make_unique<SiblingFusionTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
