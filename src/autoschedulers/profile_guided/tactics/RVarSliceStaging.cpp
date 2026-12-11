#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "util/Format.h"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr uint64_t kFallbackStackBudgetBytes = 16384;
constexpr uint64_t kFallbackL2BudgetBytes = 524288;
constexpr uint64_t kFallbackGpuSharedBudgetBytes = 24576;
constexpr int64_t kMaxBoundedRVarExtent = 128;

// Stages `RVar`-bound producers (or raw input wrappers) inside an update stage's outer `RVar`
// loop (`Stack`/`Auto` on CPU, `GPUShared` on GPU) using `ScheduleState` loop footprints and
// `MemoryHierarchy` capacity budgets.
class RVarSliceStagingTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "RVarSliceStaging";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const uint64_t stack_budget = ctx.hw_model.memory.effective_budget(
            MemoryTierId::CPUStack, kFallbackStackBudgetBytes);
        const uint64_t l2_budget = ctx.hw_model.memory.effective_budget(
            MemoryTierId::L2, kFallbackL2BudgetBytes);
        const uint64_t shared_budget = ctx.hw_model.memory.effective_budget(
            MemoryTierId::GPUShared, kFallbackGpuSharedBudgetBytes);
        const uint64_t tier_budget = is_gpu ? (shared_budget / 2) : l2_budget;
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        int emitted = 0;
        for (const FuncNode &pnode : ctx.dag.nodes) {
            if (emitted >= 6) {
                break;
            }
            if (pnode.is_output || is_extern_func(pnode) || pnode.consumers.size() != 1) {
                continue;
            }
            const FuncScheduleSpec *pspec = base_tree.find_func(pnode.name);
            if (!pspec || pspec->has_lock(ScheduleLock::Placement)) {
                continue;
            }
            const bool is_raw_wrapper = pnode.is_wrapper && pnode.producers.empty();
            if (!is_raw_wrapper && pspec->placement == PlacementKind::ComputeInline) {
                continue;
            }
            if (is_raw_wrapper && has_staging(*pspec, StagingKind::WrapEdge)) {
                continue;
            }

            const FuncNode *cnode = ctx.dag.find_node(pnode.consumers[0]);
            const FuncScheduleSpec *cspec = cnode ? base_tree.find_func(cnode->name) : nullptr;
            if (!cnode || !cspec || cspec->placement == PlacementKind::ComputeInline) {
                continue;
            }

            // Require an update stage on `cnode` that binds an RVar to one of `pnode`'s dims.
            int target_stage = -1;
            for (const EdgeFootprint &ef : cnode->incoming_edges) {
                if (ef.producer_name == pnode.name && ef.consumer_stage >= 1 &&
                    ef.binds_rvar_to_pure_dim) {
                    target_stage = ef.consumer_stage;
                    break;
                }
            }
            if (target_stage < 1) {
                continue;
            }
            const StageScheduleSpec *cst = find_stage_spec(*cspec, target_stage);
            if (cst == nullptr) {
                continue;
            }
            const SimulatedStage sim = simulate_stage_loops(*cnode, ctx.trace, *cst);
            if (!sim.valid) {
                continue;
            }

            // Pick the outermost serial RVar loop (outside GPUThread/Vectorize so barriers/SIMD stay legal).
            std::string rvar_loop;
            for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                const SimulatedLoop &sl = sim.inner_to_outer[static_cast<size_t>(k)];
                if (sl.is_rvar && sl.annotation == LoopAnnotation::Serial) {
                    rvar_loop = sl.var;
                    break;
                }
            }
            if (rvar_loop.empty()) {
                continue;
            }
            if (!is_raw_wrapper && pspec->placement == PlacementKind::ComputeAt &&
                pspec->compute_at_func == cnode->name && pspec->compute_at_var == rvar_loop) {
                continue;
            }

            const auto lfp = compute_loop_footprint(*cnode, ctx.trace, *cst, rvar_loop);
            if (!lfp.has_value()) {
                continue;
            }
            const std::vector<int64_t> pbox = compute_exact_producer_box_extents(
                ctx.dag, pnode, *cnode, lfp->pure_box, &lfp->rvar_slices);
            const uint64_t slice_bytes = compute_box_bytes(pnode, pbox);
            if (slice_bytes == 0 || slice_bytes > tier_budget) {
                continue;
            }

            const MemoryType mem = is_gpu ?
                                       MemoryType::GPUShared :
                                       (slice_bytes <= stack_budget ? MemoryType::Stack : MemoryType::Auto);
            ScheduleTree cand = base_tree;
            if (is_raw_wrapper) {
                if (!is_gpu && slice_bytes > stack_budget) {
                    continue;
                }
                StagingSpec wrap;
                wrap.kind = StagingKind::WrapEdge;
                wrap.consumer_funcs = {cnode->name};
                wrap.anchor_func = cnode->name;
                wrap.compute_at_var = rvar_loop;
                wrap.memory_type = mem;
                wrap.vec_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, ctx.hw_model.raw_profile);
                wrap.bx = ctx.tuning.tactics.shared_merge_block_x;
                wrap.by = ctx.tuning.tactics.shared_merge_block_y;
                wrap.est_bytes = slice_bytes;
                if (wrap_stage_edge(cand, ctx.dag, pnode.topo_index, std::move(wrap))) {
                    emit_move(out, std::string(name()), pnode.name, std::move(cand),
                              cnode->subgraph_id, {pnode.name, cnode->name}, prio,
                              "staged " + format_bytes(static_cast<double>(slice_bytes)) +
                                  " RVar input panel in " + (is_gpu ? std::string("GPUShared") : std::string("Stack")) +
                                  " at " + cnode->name + "." + rvar_loop,
                              ScheduleLock::Placement | ScheduleLock::Storage);
                    ++emitted;
                }
            } else if (attach_compute_at(cand, ctx.dag, pnode.topo_index, cnode->name, rvar_loop,
                                         mem, /*hoist_storage=*/false)) {
                FuncScheduleSpec *fs = cand.find_func(pnode.name);
                if (fs != nullptr) {
                    const std::vector<std::string> p_args = get_pure_storage_args(pnode);
                    if (!p_args.empty() && !pbox.empty() && !pnode.root_bounds.empty() &&
                        pbox[0] < pnode.root_bounds[0].extent_est && pbox[0] <= kMaxBoundedRVarExtent) {
                        fs->bound_extents.push_back(BoundExtentSpec{p_args[0], static_cast<int>(pbox[0])});
                    }
                    if (is_gpu) {
                        retile_attached_gpu_shared(*fs, pnode, ctx, pbox);
                    } else {
                        retile_attached(*fs, pnode, ctx, DominanceLatticeLevel::OuterTileComputeAt);
                    }
                }
                emit_move(out, std::string(name()), pnode.name, std::move(cand),
                          cnode->subgraph_id, {pnode.name, cnode->name}, prio,
                          "fused RVar-bound producer (" + format_bytes(static_cast<double>(slice_bytes)) +
                              " slice) at " + cnode->name + "." + rvar_loop + " in " +
                              (is_gpu ? std::string("GPUShared") : std::string("Stack")),
                          ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
                ++emitted;
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_rvar_slice_staging_tactic() {
    return std::make_unique<RVarSliceStagingTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
