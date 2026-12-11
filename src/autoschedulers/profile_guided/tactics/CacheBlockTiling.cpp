#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "synthesis/Tiling.h"
#include "util/Format.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr uint64_t kFallbackL1dBudgetBytes = 24576;

// Switches CPU `ComputeRoot` stages between L1D-sized 2D cache blocks and 1D scanline strips,
// deriving tile dimensions parametrically from `MemoryHierarchy` (`L1D`) and SIMD width.
class CacheBlockTilingTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "CacheBlockTiling";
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
        if (is_extern_func(node) || spec.placement != PlacementKind::ComputeRoot ||
            node.root_bounds.size() < 2 || spec.stages.empty()) {
            return {};
        }
        const uint64_t l1_budget = ctx.hw_model.memory.effective_budget(
            MemoryTierId::L1D, kFallbackL1dBudgetBytes);
        const uint64_t row_bytes =
            static_cast<uint64_t>((std::max<int64_t>)(1, node.root_bounds[0].extent_est)) *
            static_cast<uint64_t>((std::max)(1, node.bytes_per_point));
        if (row_bytes > l1_budget * 2 && node.root_bounds[1].extent_est >= 64 &&
            spec.stages[0].splits.empty()) {
            return "large 2D root stage (row " + format_bytes(static_cast<double>(row_bytes)) +
                   " > L1D budget) has no spatial tiling splits.";
        }
        return {};
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        if (ctx.hw_model.caps.is_gpu) {
            return;
        }
        const HardwareProfile &hw = ctx.hw_model.raw_profile;
        const uint64_t l1_budget = ctx.hw_model.memory.effective_budget(
            MemoryTierId::L1D, kFallbackL1dBudgetBytes);
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        int proposed_funcs = 0;
        for (const FuncNode &node : ctx.dag.nodes) {
            if (proposed_funcs >= 4) {
                break;
            }
            if (is_extern_func(node) || node.root_bounds.size() < 2 || node.stages.empty()) {
                continue;
            }
            const FuncScheduleSpec *orig = base_tree.find_func(node.name);
            if (!orig || orig->placement != PlacementKind::ComputeRoot ||
                orig->has_lock(ScheduleLock::Stages) || orig->has_lock(ScheduleLock::SplitFactors) ||
                has_upstream_attached_producers(base_tree, node.name)) {
                continue;
            }
            const int64_t ext_x = node.root_bounds[0].extent_est;
            const int64_t ext_y = node.root_bounds[1].extent_est;
            if (ext_x < 64 || ext_y < 32) {
                continue;
            }

            const int nat_v = (std::max)(2, natural_vector_lanes(node, hw));
            const int bpp = (std::max)(1, node.bytes_per_point);
            const int active_bufs = (std::max)(2, static_cast<int>(node.producers.size()) + 1);
            const double tile_pts =
                static_cast<double>(l1_budget) / static_cast<double>(bpp * active_bufs);
            const int raw_side = (std::max)(nat_v * 2, static_cast<int>(std::sqrt(std::max(16.0, tile_pts))));
            const int tx_l1 = std::min<int>(
                static_cast<int>(ext_x / 2),
                ((raw_side + nat_v - 1) / nat_v) * nat_v);
            const int ty_l1 = std::clamp<int>(
                static_cast<int>(tile_pts / std::max(1, tx_l1)), 8,
                static_cast<int>(std::min<int64_t>(64, ext_y / 2)));

            const bool currently_2d = (orig->tile_x > nat_v * 2 && orig->tile_y > 1);
            ScheduleTree cand = base_tree;
            FuncScheduleSpec *fs = cand.find_func(node.name);
            if (fs == nullptr) {
                continue;
            }
            CPUCandidateConfig ccfg;
            ccfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
            ccfg.fuse_outer_parallel = true;
            std::string rationale;
            if (!currently_2d && tx_l1 >= nat_v * 2 && ty_l1 >= 8) {
                ccfg.tile_x = tx_l1;
                ccfg.tile_y = ty_l1;
                rationale = "switched to " + std::to_string(tx_l1) + "x" + std::to_string(ty_l1) +
                            " 2D L1D-sized tile (" + format_bytes(static_cast<double>(l1_budget)) + " budget)";
            } else if (currently_2d) {
                ccfg.tile_x = 0;
                ccfg.tile_y = (std::max)(8, ty_l1);
                rationale = "switched to 1D " + std::to_string(ccfg.tile_y) +
                            "-row scanline strips for contiguous spatial streaming";
            } else {
                continue;
            }
            apply_stage_schedules(*fs, node, ctx.trace, ctx.target, hw, ccfg,
                                  GPUCandidateConfig{}, ctx.tuning.grammar);
            if (cand.structural_hash() != base_tree.structural_hash()) {
                emit_move(out, std::string(name()), node.name, std::move(cand),
                          node.subgraph_id, {node.name}, prio, std::move(rationale),
                          ScheduleLock::Stages | ScheduleLock::SplitFactors);
                ++proposed_funcs;
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_cache_block_tiling_tactic() {
    return std::make_unique<CacheBlockTilingTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
