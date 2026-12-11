#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"

#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Fuses a single-consumer `ComputeRoot` Func at that consumer's outermost `Parallel` (CPU) or
// `GPUBlock` (GPU) loop.
class RootParallelFuseTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "RootParallelFuse";
    }
    uint32_t triggers() const override {
        return TacticTrigger::MemoryBound | TacticTrigger::LaunchBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        for (int b_idx : resolve_cegar_bottlenecks(ctx)) {
            if (b_idx < 0 || b_idx >= static_cast<int>(ctx.dag.nodes.size())) {
                continue;
            }
            const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(b_idx)];
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            const bool hard_cut = node.is_output || node.is_extern || node.pyramid_octave >= 1 ||
                                  node.cut_reason == CutReason::MultiscaleBoundary ||
                                  node.cut_reason == CutReason::HistogramScatter ||
                                  node.cut_reason == CutReason::SequentialRecurrence ||
                                  node.cut_reason == CutReason::DataDependentGather;
            if (orig == nullptr || hard_cut || orig->placement != PlacementKind::ComputeRoot ||
                orig->has_lock(ScheduleLock::Placement)) {
                continue;
            }

            const auto sites = collect_effective_read_sites(ctx.dag, base_tree, node.topo_index);
            if (sites.empty()) {
                continue;
            }
            const int first_cons_idx = sites[0].first;
            bool single_consumer = true;
            for (const auto &[c_idx, _] : sites) {
                if (c_idx != first_cons_idx) {
                    single_consumer = false;
                    break;
                }
            }
            if (!single_consumer) {
                continue;
            }

            const std::string &cons_name = ctx.dag.nodes[first_cons_idx].name;
            const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
            if (cons == nullptr || cons->placement == PlacementKind::ComputeInline || cons->stages.empty()) {
                continue;
            }
            for (int k = static_cast<int>(cons->stages[0].reorder_vars.size()) - 1; k >= 0; --k) {
                const std::string &cand_v = cons->stages[0].reorder_vars[static_cast<size_t>(k)];
                const LoopAnnotation ann = get_loop_annotation(cons->stages[0], cand_v);
                if ((!is_gpu && ann == LoopAnnotation::Parallel) ||
                    (is_gpu && ann == LoopAnnotation::GPUBlock)) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    const MemoryType mem = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
                    if (attach_compute_at(cand, ctx.dag, node.topo_index, cons_name, cand_v,
                                          mem, /*hoist_storage=*/!is_gpu)) {
                        emit_local_move(out, std::string(name()), node.name, std::move(cand),
                                        node.subgraph_id, {node.name, cons_name}, prio,
                                        "fused root Func at " + cons_name + "." + cand_v +
                                            (is_gpu ? " in GPUShared" : " per parallel strip"),
                                        ScheduleLock::Placement);
                    }
                    break;
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_root_parallel_fuse_tactic() {
    return std::make_unique<RootParallelFuseTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
