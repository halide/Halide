#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "util/Format.h"

#include <algorithm>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Stages external coarse-brick or multi-site gather producers (e.g., upsampled bilateral grid
// bricks or bokeh disk gathers read across multiple consumers) locally via `WrapEdge` (`.in()`)
// into `GPUShared` (GPU) or `Stack` (CPU).
class ExternalGatherStagingTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "ExternalGatherStaging";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GatherScatter | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const uint64_t cap = is_gpu ?
                                 (tier_budget_bytes(ctx, MemoryTierId::GPUShared) / 2) :
                                 tier_budget_bytes(ctx, MemoryTierId::CPUStack);
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        int staged = 0;
        for (const FuncNode &pnode : ctx.dag.nodes) {
            if (staged >= ctx.tuning.tactics.external_gather_max_producers) {
                break;
            }
            if (pnode.is_output || is_extern_func(pnode) || pnode.consumers.empty()) {
                continue;
            }
            const FuncScheduleSpec *pspec = base_tree.find_func(pnode.name);
            if (!pspec || pspec->placement != PlacementKind::ComputeRoot ||
                pspec->has_lock(ScheduleLock::Placement) || has_staging(*pspec, StagingKind::WrapEdge)) {
                continue;
            }

            // Look for a `ComputeRoot` consumer reading `pnode` via coarse upsample (`decimation >= 4`)
            // or multi-site gather (`has_data_dependent_gather` or `call_site_count >= 2`).
            for (const std::string &cname : pnode.consumers) {
                const FuncNode *cnode = ctx.dag.find_node(cname);
                const FuncScheduleSpec *cspec = cnode ? base_tree.find_func(cname) : nullptr;
                if (!cnode || !cspec || cspec->placement != PlacementKind::ComputeRoot ||
                    cnode->subgraph_id == pnode.subgraph_id) {
                    continue;
                }
                bool coarse_or_gather = false;
                std::set<int> read_stages;
                for (const EdgeFootprint &ef : cnode->incoming_edges) {
                    if (ef.producer_name != pnode.name) {
                        continue;
                    }
                    read_stages.insert(ef.consumer_stage);
                    if ((ef.is_upsample &&
                         ef.decimation_factor >= ctx.tuning.tactics.external_gather_min_upsample_factor) ||
                        (ef.has_data_dependent_gather && ef.call_site_count >= 2)) {
                        coarse_or_gather = true;
                    }
                }
                if (!coarse_or_gather || read_stages.size() != 1) {
                    continue;
                }
                const StageScheduleSpec *cst = find_stage_spec(*cspec, *read_stages.begin());
                if (cst == nullptr) {
                    continue;
                }
                const SimulatedStage sim = simulate_stage_loops(*cnode, ctx.trace, *cst);
                if (!sim.valid || sim.inner_to_outer.empty()) {
                    continue;
                }
                std::string anchor_var;
                if (is_gpu) {
                    // Pick the innermost `GPUBlock` loop so the staged buffer is never scheduled
                    // in between GPU block loops (forbidden by Halide).
                    for (const SimulatedLoop &sl : sim.inner_to_outer) {
                        if (sl.annotation == LoopAnnotation::GPUBlock) {
                            anchor_var = sl.var;
                            break;
                        }
                    }
                } else {
                    for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                        if (sim.inner_to_outer[static_cast<size_t>(k)].annotation == LoopAnnotation::Parallel) {
                            anchor_var = sim.inner_to_outer[static_cast<size_t>(k)].var;
                            break;
                        }
                    }
                }
                if (anchor_var.empty()) {
                    continue;
                }
                const auto lfp = compute_loop_footprint(*cnode, ctx.trace, *cst, anchor_var);
                if (!lfp.has_value()) {
                    continue;
                }
                const std::vector<int64_t> pbox =
                    compute_exact_producer_box_extents(ctx.dag, pnode, *cnode, lfp->pure_box);
                const uint64_t box_bytes = compute_box_bytes(pnode, pbox);
                if (box_bytes == 0 || box_bytes > cap) {
                    continue;
                }

                StagingSpec wrap;
                wrap.kind = StagingKind::WrapEdge;
                wrap.consumer_funcs = {cnode->name};
                wrap.anchor_func = cnode->name;
                wrap.compute_at_var = anchor_var;
                wrap.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Stack;
                wrap.vec_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, ctx.hw_model.raw_profile);
                wrap.bx = ctx.tuning.tactics.shared_merge_block_x;
                wrap.by = ctx.tuning.tactics.shared_merge_block_y;
                wrap.est_bytes = box_bytes;

                ScheduleTree cand = base_tree;
                if (wrap_stage_edge(cand, ctx.dag, pnode.topo_index, std::move(wrap))) {
                    emit_move(out, std::string(name()), pnode.name, std::move(cand),
                              cnode->subgraph_id, {pnode.name, cnode->name}, prio,
                              "staged external coarse/gather brick (" +
                                  format_bytes(static_cast<double>(box_bytes)) + ") in " +
                                  (is_gpu ? std::string("GPUShared") : std::string("Stack")) +
                                  " via .in(" + cnode->name + ") at " + cnode->name + "." + anchor_var,
                              ScheduleLock::Placement | ScheduleLock::Storage);
                    ++staged;
                    break;
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_external_gather_staging_tactic() {
    return std::make_unique<ExternalGatherStagingTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
