#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "synthesis/Storage.h"
#include "util/Format.h"

#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Stages reused `ComputeRoot` (or GPU raw-input wrapper) operand tiles locally via `.in()`
// (`WrapEdge`) into `Stack` (CPU) or `GPUShared`/`GPUSharedAsync` (GPU) when the per-tile box
// fits within the target memory tier budget.
class EdgeOperandStagingTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "EdgeOperandStaging";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
        const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        int staged_count = 0;
        for (const FuncNode &pnode : ctx.dag.nodes) {
            if (staged_count >= ctx.tuning.tactics.external_gather_max_producers) {
                break;
            }
            if (pnode.is_output || is_extern_func(pnode) || pnode.consumers.size() != 1) {
                continue;
            }
            const FuncScheduleSpec *pspec = base_tree.find_func(pnode.name);
            const bool is_gpu_raw_wrap = is_gpu && pnode.is_wrapper && pnode.producers.empty();
            if (!pspec ||
                (pspec->placement != PlacementKind::ComputeRoot && !is_gpu_raw_wrap) ||
                pspec->has_lock(ScheduleLock::Placement) || has_staging(*pspec, StagingKind::WrapEdge)) {
                continue;
            }
            const FuncNode *cnode = ctx.dag.find_node(pnode.consumers[0]);
            if (cnode == nullptr || is_extern_func(*cnode)) {
                continue;
            }
            const FuncScheduleSpec *cspec = base_tree.find_func(cnode->name);
            if (cspec == nullptr || cspec->stages.empty()) {
                continue;
            }
            // On GPU, a raw-input operand read by a `ComputeAt(..., Register)` stage (e.g.
            // `filt`/`in_act` read by `conv` nested in `relu.pg_tx`) stages at the enclosing
            // `ComputeRoot` host's `GPUBlock` loop.
            const FuncNode *anchor_node = cnode;
            const FuncScheduleSpec *anchor_spec = cspec;
            if (cspec->placement != PlacementKind::ComputeRoot) {
                if (!is_gpu_raw_wrap || cspec->placement != PlacementKind::ComputeAt ||
                    cspec->compute_at_func.empty()) {
                    continue;
                }
                anchor_node = ctx.dag.find_node(cspec->compute_at_func);
                anchor_spec = anchor_node ? base_tree.find_func(anchor_node->name) : nullptr;
                if (!anchor_node || !anchor_spec ||
                    anchor_spec->placement != PlacementKind::ComputeRoot ||
                    anchor_spec->stages.empty()) {
                    continue;
                }
            }

            bool has_reuse = false;
            std::set<int> reading_stages;
            for (const EdgeFootprint &ef : cnode->incoming_edges) {
                if (ef.producer_name != pnode.name) {
                    continue;
                }
                reading_stages.insert(ef.consumer_stage);
                if (ef.call_site_count >= 2 || ef.binds_rvar_to_pure_dim) {
                    has_reuse = true;
                }
                for (int64_t sp : ef.stencil_span_per_dim) {
                    if (sp >= 3) {
                        has_reuse = true;
                    }
                }
            }
            if (!has_reuse || reading_stages.size() != 1) {
                continue;
            }
            const int read_stage = (anchor_node == cnode) ? *reading_stages.begin() : 0;
            const StageScheduleSpec *read_st = find_stage_spec(*anchor_spec, read_stage);
            if (read_st == nullptr) {
                continue;
            }
            const SimulatedStage sim = simulate_stage_loops(*anchor_node, ctx.trace, *read_st);
            if (!sim.valid || sim.inner_to_outer.empty()) {
                continue;
            }
            std::string outer_var;
            std::string inner_var;
            if (is_gpu) {
                for (const SimulatedLoop &sl : sim.inner_to_outer) {
                    if (sl.annotation == LoopAnnotation::GPUBlock) {
                        outer_var = sl.var;
                        break;
                    }
                }
            } else {
                int par_pos = -1;
                for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
                    if (sim.inner_to_outer[k].annotation == LoopAnnotation::Parallel) {
                        par_pos = k;
                        outer_var = sim.inner_to_outer[k].var;
                        break;
                    }
                }
                if (par_pos < 0) {
                    outer_var = sim.inner_to_outer.back().var;
                    par_pos = static_cast<int>(sim.inner_to_outer.size()) - 1;
                }
                for (int k = par_pos - 1; k >= 0; --k) {
                    if (!sim.inner_to_outer[k].is_rvar &&
                        sim.inner_to_outer[k].annotation == LoopAnnotation::Serial) {
                        inner_var = sim.inner_to_outer[k].var;
                        break;
                    }
                }
            }
            if (outer_var.empty()) {
                continue;
            }
            const std::string at_var = (!is_gpu && !inner_var.empty()) ? inner_var : outer_var;
            const auto loop_fp = compute_loop_footprint(*anchor_node, ctx.trace, *read_st, at_var);
            if (!loop_fp.has_value()) {
                continue;
            }
            const std::vector<int64_t> pbox =
                compute_exact_producer_box_extents(ctx.dag, pnode, *anchor_node, loop_fp->pure_box);
            const uint64_t box_bytes = compute_box_bytes(pnode, pbox);
            const uint64_t hw_shared =
                ctx.hw_model.raw_profile.gpu.threadgroup_memory_bytes > 0 ?
                    ctx.hw_model.raw_profile.gpu.threadgroup_memory_bytes :
                    shared_budget;
            const uint64_t cap = is_gpu ? hw_shared : stack_budget;
            if (box_bytes == 0 || box_bytes > cap) {
                continue;
            }

            StagingSpec wrap;
            wrap.kind = StagingKind::WrapEdge;
            wrap.consumer_funcs = {cnode->name};
            wrap.anchor_func = anchor_node->name;
            wrap.compute_at_var = at_var;
            wrap.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Stack;
            wrap.hoist_storage = false;
            wrap.vec_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, ctx.hw_model.raw_profile);
            if (is_gpu) {
                GPUCandidateConfig fb;
                fb.bx = ctx.tuning.tactics.shared_merge_block_x;
                fb.by = ctx.tuning.tactics.shared_merge_block_y;
                const auto [hbx, hby] = extract_effective_gpu_threads(*anchor_spec, fb);
                const int64_t e0 = !pbox.empty() ? pbox[0] : 1;
                adapt_gpu_shared_in_threads(
                    pnode, ctx.target, ctx.hw_model.raw_profile, e0, hbx, hby,
                    wrap.bx, wrap.by, wrap.vec_lanes);
                wrap.align_modulus = compute_coprime_stride_modulus(
                    pnode, pbox, /*is_gpu_shared=*/true, wrap.vec_lanes,
                    ctx.hw_model.raw_profile, ctx.tuning.grammar);
                if (ctx.tuning.grammar.enable_gpu_shared_async &&
                    !ctx.hw_model.caps.async_copy_units.empty()) {
                    GPUCandidateConfig ag;
                    ag.use_async_shared_copy = true;
                    try_upgrade_to_gpu_shared_async(
                        pnode, *anchor_node, pspec->placement, pbox, ctx.target, ag,
                        ctx.tuning.grammar, wrap);
                }
            } else {
                wrap.bx = ctx.tuning.tactics.shared_merge_block_x;
                wrap.by = ctx.tuning.tactics.shared_merge_block_y;
            }
            wrap.est_bytes = box_bytes;
            const bool is_async = (wrap.memory_type == MemoryType::GPUSharedAsync);

            ScheduleTree cand = base_tree;
            if (wrap_stage_edge(cand, ctx.dag, pnode.topo_index, std::move(wrap))) {
                emit_move(out, std::string(name()), pnode.name, std::move(cand),
                          cnode->subgraph_id, {pnode.name, cnode->name}, prio,
                          "staged reused " + format_bytes(static_cast<double>(box_bytes)) +
                              " operand tile in " +
                              (is_async ? std::string("GPUSharedAsync") :
                               is_gpu   ? std::string("GPUShared") :
                                          std::string("Stack")) +
                              " via .in(" + cnode->name + ") at " + anchor_node->name + "." + at_var,
                          ScheduleLock::Placement | ScheduleLock::Storage);
                ++staged_count;
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_edge_operand_staging_tactic() {
    return std::make_unique<EdgeOperandStagingTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
