#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "schedule/State.h"
#include "synthesis/Legality.h"
#include "synthesis/Storage.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// When `compute_with` fuses sibling producers (`s_a`, `s_b`, ...) onto a shared anchor loop,
// stages any common `ComputeRoot` operand `P` read by >= 2 members of the sibling group through
// a single `.in(...)` tile in `GPUShared`/`GPUSharedAsync` (GPU) or `Stack` (CPU) so both
// co-scheduled siblings share one on-chip load instead of duplicating DRAM traffic.
void propose_coscheduled_sibling_staging(const TacticalContext &ctx,
                                         const ScheduleTree &fused_tree,
                                         const Subgraph &sg,
                                         std::vector<ScheduleMove> &out) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    const uint64_t cap = is_gpu ? shared_budget : stack_budget;

    std::map<std::string, std::vector<std::string>> sibling_groups;
    for (const FuncScheduleSpec &fs : fused_tree.funcs) {
        if (!fs.compute_with_func.empty()) {
            auto &members = sibling_groups[fs.compute_with_func];
            if (members.empty()) {
                members.push_back(fs.compute_with_func);
            }
            members.push_back(fs.func_name);
        }
    }
    for (const auto &[host_name, members] : sibling_groups) {
        if (members.size() < 2) {
            continue;
        }
        const FuncNode *hnode = ctx.dag.find_node(host_name);
        const FuncScheduleSpec *hspec = hnode ? fused_tree.find_func(host_name) : nullptr;
        if (!hnode || !hspec || hspec->placement != PlacementKind::ComputeRoot ||
            hspec->stages.empty()) {
            continue;
        }
        std::string outer_anchor;
        std::string inner_anchor;
        if (!find_root_host_anchors(*hnode, ctx.trace, fused_tree, is_gpu,
                                    &outer_anchor, &inner_anchor)) {
            continue;
        }
        const std::string at_var = (!is_gpu && !inner_anchor.empty()) ? inner_anchor : outer_anchor;
        if (at_var.empty()) {
            continue;
        }
        const auto lfp = compute_loop_footprint(*hnode, ctx.trace, hspec->stages[0], at_var);
        if (!lfp.has_value()) {
            continue;
        }

        const std::set<std::string> member_set(members.begin(), members.end());
        ScheduleTree staged = fused_tree;
        std::set<std::string> mutated(members.begin(), members.end());
        int wrapped = 0;
        for (const FuncNode &pnode : ctx.dag.nodes) {
            if (wrapped >= 2) {
                break;
            }
            if (pnode.is_output || is_extern_func(pnode) || member_set.count(pnode.name) > 0) {
                continue;
            }
            const FuncScheduleSpec *pspec = staged.find_func(pnode.name);
            if (!pspec || pspec->placement != PlacementKind::ComputeRoot ||
                pspec->has_lock(ScheduleLock::Placement) ||
                has_staging(*pspec, StagingKind::WrapEdge) ||
                has_staging(*pspec, StagingKind::SplitCone)) {
                continue;
            }
            std::vector<std::string> shared_consumers;
            for (const std::string &cn : pnode.consumers) {
                if (member_set.count(cn) > 0) {
                    shared_consumers.push_back(cn);
                }
            }
            if (shared_consumers.size() < 2) {
                continue;
            }
            const std::vector<int64_t> pbox =
                compute_exact_producer_box_extents(ctx.dag, pnode, *hnode, lfp->pure_box);
            const uint64_t pbytes = compute_box_bytes(pnode, pbox);
            if (pbytes == 0 || pbytes > cap) {
                continue;
            }
            StagingSpec wrap;
            wrap.kind = StagingKind::WrapEdge;
            wrap.consumer_funcs = shared_consumers;
            wrap.anchor_func = hnode->name;
            wrap.compute_at_var = at_var;
            wrap.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Stack;
            wrap.vec_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, ctx.hw_model.raw_profile);
            if (is_gpu) {
                GPUCandidateConfig fb;
                fb.bx = ctx.tuning.tactics.shared_merge_block_x;
                fb.by = ctx.tuning.tactics.shared_merge_block_y;
                const auto [hbx, hby] = extract_effective_gpu_threads(*hspec, fb);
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
                        pnode, *hnode, pspec->placement, pbox, ctx.target, ag,
                        ctx.tuning.grammar, wrap);
                }
            } else {
                wrap.bx = ctx.tuning.tactics.shared_merge_block_x;
                wrap.by = ctx.tuning.tactics.shared_merge_block_y;
            }
            wrap.est_bytes = pbytes;
            if (wrap_stage_edge(staged, ctx.dag, pnode.topo_index, std::move(wrap))) {
                mutated.insert(pnode.name);
                ++wrapped;
            }
        }
        if (wrapped > 0 && staged.structural_hash() != fused_tree.structural_hash()) {
            emit_move(out, "FuseSiblings:CoScheduledSiblingStaging", host_name, std::move(staged),
                      sg.id, std::move(mutated), ctx.tuning.tactics.sibling_fusion_priority,
                      "co-staged shared operand tile in " +
                          (is_gpu ? std::string("GPUShared") : std::string("Stack")) +
                          " across compute_with sibling group anchored at " + host_name + "." + at_var,
                      ScheduleLock::Placement | ScheduleLock::Storage);
        }
    }
}

class FuseSiblingsTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "FuseSiblings";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::LaunchBound | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        for (const Subgraph &sg : ctx.dag.subgraphs) {
            if (ctx.target_subgraph_id >= 0 && sg.id != ctx.target_subgraph_id) {
                continue;
            }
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
                emit_move(out, "FuseSiblings", first_fn, cand, sg.id, std::move(mutated),
                          ctx.tuning.tactics.sibling_fusion_priority,
                          "fused sibling producer loops via compute_with to share input reads in one pass",
                          ScheduleLock::Placement);
                propose_coscheduled_sibling_staging(ctx, cand, sg, out);
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_fuse_siblings_tactic() {
    return std::make_unique<FuseSiblingsTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
