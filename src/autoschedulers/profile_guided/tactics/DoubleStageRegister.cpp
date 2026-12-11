#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "synthesis/Storage.h"

#include <algorithm>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Attaches second-level per-thread `MemoryType::Register` load staging (`.in().in()`) onto
// single-consumer `GPUShared` / `GPUSharedAsync` `WrapEdge` panels so inner RVar/stencil loops
// read from registers instead of repeated shared-memory loads.
class DoubleStageRegisterTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "DoubleStageRegister";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::MemoryBound | TacticTrigger::ComputeBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        if (!ctx.hw_model.caps.is_gpu) {
            return;
        }
        const double prio = ctx.tuning.tactics.local_rewrite_priority;
        for (const FuncNode &node : ctx.dag.nodes) {
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig || orig->has_lock(ScheduleLock::Storage)) {
                continue;
            }
            // Path A: attach second-level register staging onto an existing `GPUShared` `WrapEdge`.
            for (size_t si = 0; si < orig->stagings.size(); ++si) {
                const StagingSpec &vn = orig->stagings[si];
                if (vn.kind != StagingKind::WrapEdge || vn.stage_loads_in_registers ||
                    vn.consumer_funcs.size() != 1 ||
                    (vn.memory_type != MemoryType::GPUShared &&
                     vn.memory_type != MemoryType::GPUSharedAsync)) {
                    continue;
                }
                const FuncNode *cnode = ctx.dag.find_node(vn.consumer_funcs[0]);
                const FuncScheduleSpec *cspec = cnode ? base_tree.find_func(cnode->name) : nullptr;
                if (!cnode || !cspec || cspec->stages.empty()) {
                    continue;
                }
                std::vector<int64_t> c_outer_box;
                if (!cspec->bound_extents.empty()) {
                    for (const BoundExtentSpec &be : cspec->bound_extents) {
                        c_outer_box.push_back(be.extent);
                    }
                } else {
                    for (const DimBound &db : cnode->root_bounds) {
                        c_outer_box.push_back(db.extent_est);
                    }
                }
                GPUCandidateConfig gcfg;
                gcfg.bx = vn.bx > 0 ? vn.bx : ctx.tuning.tactics.clone_block_x;
                gcfg.by = vn.by > 0 ? vn.by : ctx.tuning.tactics.clone_block_y;
                const auto [eff_bx, eff_by] = extract_effective_gpu_threads(*cspec, gcfg);
                gcfg.bx = eff_bx;
                gcfg.by = eff_by;
                gcfg.stage_rvar_in_shared = true;

                StagingSpec upgraded = vn;
                try_attach_register_load_stage_in(
                    ctx.dag, node, *cnode, *cspec, c_outer_box, gcfg, ctx.tuning.grammar, upgraded);
                if (!upgraded.stage_loads_in_registers) {
                    continue;
                }

                ScheduleTree cand = base_tree;
                FuncScheduleSpec *fs = cand.find_func(node.name);
                if (fs == nullptr || si >= fs->stagings.size()) {
                    continue;
                }
                fs->stagings[si] = std::move(upgraded);
                emit_move(out, std::string(name()), node.name, std::move(cand),
                          cnode->subgraph_id, {node.name, cnode->name}, prio,
                          "added register double-staging (.in().in()) at " + cnode->name + "." +
                              fs->stagings[si].reg_compute_at_var +
                              " to keep shared-memory panel operands in registers",
                          ScheduleLock::Storage);
            }

            // Path B: attach per-thread `MemoryType::Register` load staging (`.in()`) onto a
            // `ComputeAt(..., GPUShared)` producer (e.g. a shared 2D stencil tile read by a
            // thread-coarsened consumer such as `gray` in Harris or a multi-tap filter).
            if (orig->placement == PlacementKind::ComputeAt &&
                orig->memory_type == MemoryType::GPUShared &&
                orig->stagings.empty() && !orig->compute_at_func.empty() &&
                !orig->compute_at_var.empty()) {
                const FuncNode *hnode = ctx.dag.find_node(orig->compute_at_func);
                const FuncScheduleSpec *hspec = hnode ? base_tree.find_func(hnode->name) : nullptr;
                if (!hnode || !hspec || hspec->stages.empty() || hspec->unroll_factor < 4) {
                    continue;
                }
                const auto hfp = compute_loop_footprint(
                    *hnode, ctx.trace, hspec->stages[0], orig->compute_at_var);
                if (!hfp.has_value()) {
                    continue;
                }
                GPUCandidateConfig gcfg;
                gcfg.bx = ctx.tuning.tactics.shared_merge_block_x;
                gcfg.by = ctx.tuning.tactics.shared_merge_block_y;
                const auto [eff_bx, eff_by] = extract_effective_gpu_threads(*hspec, gcfg);
                gcfg.bx = eff_bx;
                gcfg.by = eff_by;
                gcfg.stage_rvar_in_shared = true;

                StagingSpec reg_in;
                reg_in.kind = StagingKind::WrapEdge;
                reg_in.anchor_func = hnode->name;
                reg_in.compute_at_var = orig->compute_at_var;
                reg_in.memory_type = MemoryType::Register;
                reg_in.bx = eff_bx;
                reg_in.by = eff_by;
                try_attach_register_load_stage_in(
                    ctx.dag, node, *hnode, *hspec, hfp->pure_box, gcfg, ctx.tuning.grammar, reg_in);
                if (!reg_in.stage_loads_in_registers) {
                    continue;
                }
                const std::string reg_at_var = reg_in.compute_at_var;
                ScheduleTree cand = base_tree;
                if (wrap_stage_edge(cand, ctx.dag, node.topo_index, std::move(reg_in))) {
                    emit_move(out, std::string(name()), node.name, std::move(cand),
                              hnode->subgraph_id, {node.name, hnode->name}, prio,
                              "added per-thread register load staging (.in()) on GPUShared tile at " +
                                  hnode->name + "." + reg_at_var,
                              ScheduleLock::Storage);
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_double_stage_register_tactic() {
    return std::make_unique<DoubleStageRegisterTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
