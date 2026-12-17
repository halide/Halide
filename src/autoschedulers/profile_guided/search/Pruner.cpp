#include "search/Pruner.h"

#include "ASLog.h"
#include "analysis/Dataflow.h"
#include "estimates/Footprint.h"
#include "estimates/Roofline.h"
#include "search/Capacity.h"
#include "synthesis/Candidates.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Checks that all subgraph Func indices are valid, present in `candidate`, and do not inline
// output, extern, or multi-stage update Funcs.
std::optional<CapacityViolation> validate_subgraph_specs(const ScheduleTree &candidate,
                                                         const FuncGraphInfo &dag,
                                                         const Subgraph &sg) {
    for (int f_idx : sg.func_indices) {
        const FuncNode *node_ptr = dag.node_at(f_idx);
        if (node_ptr == nullptr) {
            return CapacityViolation{
                RejectKind::InvalidSubgraph, kInvalidFuncId, 0, 0, "Invalid Func index in subgraph"};
        }
        const FuncNode &node = *node_ptr;
        const FuncScheduleSpec *spec = candidate.spec_for(node);
        if (!spec) {
            return CapacityViolation{
                RejectKind::InvalidSubgraph, static_cast<FuncId>(f_idx), 0, 0,
                "Missing FuncScheduleSpec for '" + node.name + "'"};
        }
        if (spec->placement == PlacementKind::ComputeInline &&
            (node.is_output || node.is_extern || node.stages.size() > 1)) {
            return CapacityViolation{
                RejectKind::IllegalInline, static_cast<FuncId>(f_idx), 0, 0,
                "Illegal ComputeInline on output, extern, or update Func '" + node.name + "'"};
        }
    }
    return std::nullopt;
}

}  // namespace

bool is_hard_reject(RejectKind kind) {
    switch (kind) {
    case RejectKind::IllegalInline:
    case RejectKind::GpuThreads:
    case RejectKind::GpuSharedMemory:
    case RejectKind::MemoryLimit:
        return true;
    default:
        return false;
    }
}

PruneDecision evaluate_and_prune_subgraph(ScheduleTree &candidate,
                                          const FuncGraphInfo &dag,
                                          const TraceReport &trace,
                                          int subgraph_id,
                                          const HardwareModel &hw_model,
                                          uint64_t memory_limit_bytes,
                                          const TuningConfig &tuning) {
    PruneDecision decision;
    auto reject = [&](CapacityViolation &&violation) {
        decision.feasible = false;
        decision.reject_kind = violation.kind;
        decision.reject_reason = std::move(violation.reason);
        return decision;
    };
    Subgraph fallback_sg;
    const Subgraph *sg = resolve_subgraph(dag, subgraph_id, &fallback_sg);
    if (!sg || sg->func_indices.empty()) {
        return decision;
    }

    if (auto spec_err = validate_subgraph_specs(candidate, dag, *sg)) {
        return reject(std::move(*spec_err));
    }

    const HardwareProfile &hw = hw_model.raw_profile;
    SubgraphFootprintPlan plan = compute_subgraph_footprints(candidate, dag, trace, *sg, hw);
    const PrunerConfig &ptune = tuning.pruner;

    // Pre-populate L1, L2, TLB, and Roofline annotations so rejected candidates still carry
    // complete diagnostic metrics for soft-bound fallback ranking without structural mutation.
    annotate_subgraph_capacity_metrics(candidate, dag, *sg, plan, hw_model, tuning);
    evaluate_roofline_lower_bound(
        candidate, dag, trace, *sg, plan, hw_model, &decision.roofline_lower_bound_ns, ptune);

    auto violation = check_subgraph_capacities(
        candidate, dag, *sg, plan, hw_model, memory_limit_bytes, tuning);
    if (!violation.has_value()) {
        demote_oversized_stack_allocations(candidate, dag, *sg, plan, hw_model, tuning);
        decision.feasible = true;
        return decision;
    }

    if (violation->kind != RejectKind::TlbThrashing) {
        return reject(std::move(*violation));
    }

    // Run TLB repair and post-repair verification on a working copy so a candidate that fails
    // after repair is never left mutated when later reused by the soft-bound fallback.
    ScheduleTree working = candidate;
    SubgraphFootprintPlan working_plan = plan;
    bool tlb_repaired = false;
    if (auto rep_violation = try_repair_subgraph_tlb_pages(
            working, dag, *sg, working_plan, trace, hw_model, &tlb_repaired, ptune)) {
        return reject(std::move(*rep_violation));
    }

    if (auto post_violation = check_subgraph_capacities(
            working, dag, *sg, working_plan, hw_model, memory_limit_bytes, tuning)) {
        return reject(std::move(*post_violation));
    }

    demote_oversized_stack_allocations(working, dag, *sg, working_plan, hw_model, tuning);
    annotate_subgraph_capacity_metrics(working, dag, *sg, working_plan, hw_model, tuning);
    evaluate_roofline_lower_bound(
        working, dag, trace, *sg, working_plan, hw_model, &decision.roofline_lower_bound_ns, ptune);
    candidate = std::move(working);
    decision.repaired_tlb = tlb_repaired;
    decision.feasible = true;
    return decision;
}

PruneDecision evaluate_and_prune_subgraph(ScheduleTree &candidate,
                                          const FuncGraphInfo &dag,
                                          const TraceReport &trace,
                                          int subgraph_id,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          uint64_t memory_limit_bytes,
                                          const TuningConfig &tuning) {
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    return evaluate_and_prune_subgraph(
        candidate, dag, trace, subgraph_id, hw_model, memory_limit_bytes, tuning);
}

namespace {

struct DiversitySignature {
    std::string coarse_archetype;
    std::string fine_signature;
};

struct SubgraphPlacementSummary {
    int num_inline = 0;
    int num_sliding_window = 0;
    int num_tile_2d = 0;
    int num_strip_1d = 0;
    int num_internal_root = 0;
    int num_gpu_shared = 0;
    int num_gpu_reg = 0;
    int num_shared_in = 0;
    int num_async_in = 0;
    bool has_reg_in = false;
    int max_reg_unroll = 1;
    bool has_rfactor = false;
    bool has_atomic = false;
    bool has_compute_with = false;
    bool has_tensor_tile = false;
    bool has_gpu_lanes = false;
    bool has_matrix_tile = false;
    bool has_self_wrap = false;
    bool has_split_cone = false;
    bool has_sme_streaming = false;
    bool sink_has_2d_tile = false;
    bool sink_has_x_tile = false;
    bool sink_has_unroll = false;
    bool sink_has_inner_perm = false;
    bool sink_has_phase_y = false;
};

// Maps subgraph placement counts into a coarse strategy archetype name before RDom/fusion suffixes.
std::string classify_base_coarse_archetype(const SubgraphPlacementSummary &s,
                                           bool is_gpu,
                                           const PrunerConfig &ptune) {
    if (is_gpu) {
        if (s.num_internal_root > 0) {
            if (s.num_gpu_shared >= ptune.multi_kernel_shared_min_buffers) {
                if (s.num_gpu_shared > s.num_internal_root) {
                    return s.num_gpu_reg > 0 ?
                               "gpu_multi_kernel_deep_shared_reg" :
                               "gpu_multi_kernel_deep_shared";
                }
                return "gpu_multi_kernel_shared";
            }
            if (s.num_shared_in >= ptune.multi_kernel_shared_min_buffers) {
                return s.has_reg_in ? "gpu_multi_kernel_reg_in" : "gpu_multi_kernel_sh_in";
            }
            if (s.num_inline > s.num_internal_root) {
                return "gpu_multi_kernel_inline";
            }
            return "gpu_multi_kernel";
        }
        if (s.num_gpu_shared == 1) {
            return "gpu_shared_hub_fused";
        }
        if (s.num_gpu_shared > 1) {
            return (s.num_inline >= s.num_gpu_shared * 2) ?
                       "gpu_shared_compact_fused" :
                       "gpu_shared_fused";
        }
        if (s.num_tile_2d + s.num_strip_1d + s.num_sliding_window > 0) {
            return "gpu_local_fused";
        }
        if (s.num_inline > 0) {
            return "gpu_inline_fused";
        }
        return s.sink_has_unroll ? "gpu_single_unrolled" : "gpu_single_base";
    }

    if (s.num_sliding_window > 0) {
        return s.sink_has_x_tile ? "cpu_tile_2d_sliding" : "cpu_sliding_window";
    }
    if (s.num_tile_2d > 0) {
        return "cpu_tile_fused_2d";
    }
    if (s.num_strip_1d > 0) {
        return "cpu_strip_fused_1d";
    }
    if (s.num_internal_root > 0) {
        return "cpu_conservative_root";
    }
    if (s.num_inline > 0) {
        return "cpu_all_inline";
    }
    if (s.sink_has_2d_tile) {
        return s.sink_has_unroll ? "cpu_single_2d_unrolled" : "cpu_single_2d";
    }
    return "cpu_single_1d";
}

// Computes coarse strategy archetype and fine per-Func placement signature for diversity-aware
// candidate selection. Pure function.
DiversitySignature compute_diversity_signature(const ScheduleTree &candidate,
                                               const FuncGraphInfo &dag,
                                               const Subgraph &sg,
                                               bool is_gpu,
                                               const PrunerConfig &ptune) {
    const std::unordered_set<int> cut_sinks(sg.root_cut_func_indices.begin(),
                                            sg.root_cut_func_indices.end());
    SubgraphPlacementSummary summary;
    std::ostringstream fine;

    for (int f_idx : sg.func_indices) {
        const FuncNode *node_ptr = dag.node_at(f_idx);
        if (node_ptr == nullptr) {
            continue;
        }
        const FuncNode &node = *node_ptr;
        const FuncScheduleSpec *spec = candidate.spec_for(node);
        if (!spec) {
            continue;
        }

        const bool is_sink = node.is_structural_cut || node.is_output ||
                             cut_sinks.count(f_idx) || node.consumers.empty();

        bool func_has_self_wrap = false;
        int wrap_mem = -1;
        for (const StagingSpec &vn : spec->stagings) {
            if (vn.kind == StagingKind::WrapEdge) {
                wrap_mem = static_cast<int>(vn.memory_type);
                ++summary.num_shared_in;
                if (vn.memory_type == MemoryType::GPUSharedAsync) {
                    ++summary.num_async_in;
                }
                if (vn.stage_loads_in_registers) {
                    summary.has_reg_in = true;
                }
                if (!vn.compute_with_peer_func.empty()) {
                    summary.has_compute_with = true;
                }
            } else if (vn.kind == StagingKind::SelfWrapRoot) {
                func_has_self_wrap = true;
                summary.has_self_wrap = true;
                if (vn.memory_type == MemoryType::Tile) {
                    summary.has_matrix_tile = true;
                }
            } else if (vn.kind == StagingKind::SplitCone) {
                summary.has_split_cone = true;
            }
        }
        // Also detect upstream `SplitCone` clones targeting a consumer inside this subgraph
        // (e.g. `gPyramid0.clone_in(f4)` anchored inside `gPyramid1`).
        for (const std::string &pname : node.producers) {
            if (const FuncScheduleSpec *ps = candidate.find_func(pname)) {
                for (const StagingSpec &vn : ps->stagings) {
                    if (vn.kind == StagingKind::SplitCone &&
                        std::find(vn.consumer_funcs.begin(), vn.consumer_funcs.end(), node.name) !=
                            vn.consumer_funcs.end()) {
                        summary.has_split_cone = true;
                        break;
                    }
                }
            }
        }
        fine << static_cast<int>(spec->placement) << ':'
             << static_cast<int>(spec->memory_type) << ':'
             << (spec->fold_storage.has_value() ? 1 : 0) << ':'
             << spec->unroll_factor << ':'
             << (func_has_self_wrap ? 1 : 0) << ':'
             << wrap_mem << ';';

        summary.max_reg_unroll = (std::max)(summary.max_reg_unroll, spec->unroll_factor);
        if (!spec->compute_with_func.empty()) {
            summary.has_compute_with = true;
        }
        if (!spec->tile_extents.empty()) {
            summary.has_tensor_tile = true;
        }
        for (const auto &st : spec->stages) {
            if (st.rfactor.enabled) {
                summary.has_rfactor = true;
            }
            if (st.use_atomic) {
                summary.has_atomic = true;
            }
            if (!st.sme_streaming_var().empty()) {
                summary.has_sme_streaming = true;
            }
            for (const auto &lb : st.bindings) {
                if (lb.annotation == LoopAnnotation::GPULane) {
                    summary.has_gpu_lanes = true;
                }
            }
        }
        if (spec->memory_type == MemoryType::Tile) {
            summary.has_matrix_tile = true;
        }
        if (spec->memory_type == MemoryType::GPUShared) {
            ++summary.num_gpu_shared;
        } else if (is_gpu && spec->placement == PlacementKind::ComputeAt &&
                   spec->memory_type == MemoryType::Register) {
            ++summary.num_gpu_reg;
        }

        if (is_sink) {
            const auto [tx, ty] = infer_tile_xy(node, *spec);
            (void)tx;
            if (ty > 1) {
                summary.sink_has_2d_tile = true;
            }
            if (!spec->stages.empty()) {
                for (const SplitDirective &sp : spec->stages[0].splits) {
                    if (!sp.is_rvar && sp.inner_var == "pg_xtile") {
                        summary.sink_has_x_tile = true;
                    } else if (!sp.is_rvar && sp.outer_var == "pg_yio") {
                        summary.sink_has_phase_y = true;
                    }
                }
            }
            if (spec->unroll_factor > 1) {
                summary.sink_has_unroll = true;
            }
            if (node.root_bounds.size() >= 3 &&
                !is_channel_hoisted_outside_spatial_tile(node, *spec, node.root_bounds[2].var)) {
                summary.sink_has_inner_perm = true;
            }
            continue;
        }

        switch (spec->placement) {
        case PlacementKind::ComputeInline:
            ++summary.num_inline;
            break;
        case PlacementKind::StoreAtComputeAt:
            ++summary.num_sliding_window;
            break;
        case PlacementKind::ComputeAt: {
            const auto [tx, ty] = infer_tile_xy(node, *spec);
            (void)tx;
            if (ty > 1 || spec->memory_type == MemoryType::GPUShared) {
                ++summary.num_tile_2d;
            } else {
                ++summary.num_strip_1d;
            }
            break;
        }
        case PlacementKind::ComputeRoot: {
            const bool is_fused_tile_mma = std::any_of(
                spec->stagings.begin(), spec->stagings.end(), [](const StagingSpec &vn) {
                    return vn.kind == StagingKind::SelfWrapRoot &&
                           vn.memory_type == MemoryType::Tile &&
                           !vn.anchor_func.empty() && !vn.compute_at_var.empty();
                });
            if (is_fused_tile_mma) {
                ++summary.num_gpu_shared;
                ++summary.num_tile_2d;
            } else {
                ++summary.num_internal_root;
            }
            break;
        }
        }
    }

    std::string coarse = classify_base_coarse_archetype(summary, is_gpu, ptune);
    const bool is_all_root = (coarse == "cpu_conservative_root" || coarse == "gpu_multi_kernel");
    if (summary.has_rfactor) {
        coarse += "+rfactor";
    } else if (summary.has_atomic) {
        coarse += "+atomic";
    }
    if (!is_all_root) {
        if (summary.num_async_in > 0) {
            coarse += "+cp_async";
        } else if (summary.has_reg_in) {
            coarse += "+reg_in";
        } else if (summary.num_shared_in > 0) {
            coarse += "+sh_in";
        }
        if (summary.max_reg_unroll >= ptune.reg_unroll_archetype_large) {
            coarse += "+reg8";
        } else if (summary.max_reg_unroll >= ptune.reg_unroll_archetype_small) {
            coarse += "+reg2d";
        }
        if (summary.has_tensor_tile) {
            coarse += summary.has_gpu_lanes ? "+tensor1w" : "+tensor";
        } else if (summary.has_gpu_lanes && (!is_gpu || summary.num_internal_root == 0)) {
            coarse += "+lanes";
        }
        if (summary.has_compute_with && (!is_gpu || summary.num_internal_root > 0)) {
            coarse += "+cwith";
        }
        if (summary.sink_has_inner_perm) {
            coarse += "+perm_in";
        }
        if (!is_gpu && summary.sink_has_phase_y) {
            coarse += "+py";
        }
    }

    if (summary.has_self_wrap) {
        coarse += "+selfwrap";
    }
    if (summary.has_split_cone) {
        coarse += "+clone";
    }
    if (summary.has_matrix_tile) {
        coarse += "+mma";
    }
    if (summary.has_sme_streaming) {
        coarse += "+sme2";
    }

    fine << "|rf=" << (summary.has_rfactor ? 1 : 0)
         << "|at=" << (summary.has_atomic ? 1 : 0)
         << "|sw=" << (summary.has_self_wrap ? 1 : 0)
         << "|mma=" << (summary.has_matrix_tile ? 1 : 0)
         << "|cl=" << (summary.has_split_cone ? 1 : 0)
         << "|sme2=" << (summary.has_sme_streaming ? 1 : 0)
         << "|cw=" << (summary.has_compute_with ? 1 : 0)
         << "|2d=" << (summary.sink_has_2d_tile ? 1 : 0)
         << "|xt=" << (summary.sink_has_x_tile ? 1 : 0);

    return {coarse, fine.str()};
}

struct EvaluatedCandidate {
    ScheduleTree tree;
    uint64_t hash = 0;
    double roofline_ns = 0.0;
    int gpu_tiebreak = 0;
    DiversitySignature sig;
};

// Tie-break score (higher is better) for GPU schedules with equal Roofline bounds: prefers
// full-warp X coalescing (`tile_x >= warp`) and higher threadgroup occupancy up to
// `min(max_threads_per_threadgroup, 8 * warp)` instead of breaking ties by structural hash.
int compute_gpu_block_tiebreak_score(const ScheduleTree &candidate,
                                     const FuncGraphInfo &dag,
                                     const Subgraph *sg,
                                     const HardwareProfile &hw) {
    if (!sg || sg->func_indices.empty()) {
        return 0;
    }
    const int sink_idx = !sg->root_cut_func_indices.empty() ?
                             sg->root_cut_func_indices.back() :
                             sg->func_indices.back();
    const FuncNode *sink_node = dag.node_at(sink_idx);
    const FuncScheduleSpec *spec = sink_node ? candidate.spec_for(*sink_node) : nullptr;
    if (!spec || spec->stages.empty()) {
        return 0;
    }
    const int warp = (std::max)(1, hw.gpu.warp_or_simdgroup_width);
    const int target_threads =
        (std::min)((std::max)(warp, hw.gpu.max_threads_per_threadgroup), warp * 8);
    const int bx = (std::max)(1, spec->tile_x);
    const int by = (std::max)(1, spec->tile_y);
    const int threads = (std::min)(target_threads, bx * by);
    const int coalesced_bonus = (bx >= warp) ? (target_threads + 1) : 0;
    return coalesced_bonus + threads;
}

// Deduplicates input schedules by `structural_hash()`, preserving first-seen order.
std::vector<ScheduleTree> deduplicate_candidates_by_hash(std::vector<ScheduleTree> candidates) {
    std::vector<ScheduleTree> unique_inputs;
    unique_inputs.reserve(candidates.size());
    std::unordered_set<uint64_t> seen_hashes;
    for (auto &cand : candidates) {
        if (seen_hashes.insert(cand.structural_hash()).second) {
            unique_inputs.push_back(std::move(cand));
        }
    }
    return unique_inputs;
}

// Retains soft-bounded candidates (excluding `is_hard_reject` violations) plus a
// baseline schedule when strict cache bounds prune every candidate in `subgraph_id`.
std::vector<ScheduleTree> build_soft_bounded_fallback_candidates(
    std::vector<ScheduleTree> &unique_inputs,
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    int subgraph_id,
    const Target &target,
    const HardwareProfile &hw,
    const HardwareModel &hw_model,
    int k,
    uint64_t memory_limit_bytes,
    const TuningConfig &tuning) {
    aslog(1) << "ProfileGuided: strict cache bounds pruned all " << unique_inputs.size()
             << " candidates in subgraph " << subgraph_id
             << "; retaining top soft-bounded candidates + baseline.\n";

    std::vector<std::pair<double, ScheduleTree>> soft_pool;
    for (auto &cand : unique_inputs) {
        const PruneDecision dec = evaluate_and_prune_subgraph(
            cand, dag, trace, subgraph_id, hw_model, memory_limit_bytes, tuning);
        if (!is_hard_reject(dec.reject_kind) &&
            std::isfinite(dec.roofline_lower_bound_ns) &&
            dec.roofline_lower_bound_ns > 0.0) {
            soft_pool.emplace_back(dec.roofline_lower_bound_ns, std::move(cand));
        }
    }
    std::sort(soft_pool.begin(), soft_pool.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });

    std::vector<ScheduleTree> fallback_out;
    const int keep_soft = (std::min)((std::max)(1, k - 1), static_cast<int>(soft_pool.size()));
    for (int i = 0; i < keep_soft; ++i) {
        fallback_out.push_back(std::move(soft_pool[static_cast<size_t>(i)].second));
    }

    ScheduleTree baseline = generate_baseline_schedule(dag, target, hw, tuning);
    if (!baseline.funcs.empty()) {
        (void)evaluate_and_prune_subgraph(
            baseline, dag, trace, subgraph_id, hw_model, memory_limit_bytes, tuning);
    }
    if (!baseline.funcs.empty() || fallback_out.empty()) {
        fallback_out.push_back(std::move(baseline));
    }
    return fallback_out;
}

// Selects up to `k` indices from Roofline-sorted `feasible` across 3 passes (coarse archetype
// representatives, fine placement signatures up to `k / 2`, then pure Roofline rank), ordering
// fused archetypes ahead of multi-kernel `AllRoot` in Pass 1 so fast-compiling fused schedules
// run first under tight profiling budgets.
std::vector<size_t> select_diverse_top_k_indices(const std::vector<EvaluatedCandidate> &feasible,
                                                 int k) {
    std::vector<bool> picked(feasible.size(), false);
    std::vector<size_t> selected_indices;
    selected_indices.reserve(static_cast<size_t>(k));

    std::unordered_set<std::string> seen_coarse;
    for (size_t i = 0; i < feasible.size() && static_cast<int>(selected_indices.size()) < k; ++i) {
        if (seen_coarse.insert(feasible[i].sig.coarse_archetype).second) {
            picked[i] = true;
            selected_indices.push_back(i);
        }
    }

    const int fine_diversity_cap = (std::max)(static_cast<int>(selected_indices.size()), k / 2);
    std::unordered_set<std::string> seen_fine;
    for (size_t idx : selected_indices) {
        seen_fine.insert(feasible[idx].sig.fine_signature);
    }
    for (size_t i = 0;
         i < feasible.size() && static_cast<int>(selected_indices.size()) < fine_diversity_cap;
         ++i) {
        if (!picked[i] && seen_fine.insert(feasible[i].sig.fine_signature).second) {
            picked[i] = true;
            selected_indices.push_back(i);
        }
    }

    for (size_t i = 0; i < feasible.size() && static_cast<int>(selected_indices.size()) < k; ++i) {
        if (!picked[i]) {
            picked[i] = true;
            selected_indices.push_back(i);
        }
    }

    const size_t num_pass1 = seen_coarse.size();
    if (selected_indices.size() > num_pass1) {
        std::sort(selected_indices.begin() + static_cast<std::ptrdiff_t>(num_pass1),
                  selected_indices.end());
    }
    std::stable_sort(
        selected_indices.begin(),
        selected_indices.begin() + static_cast<std::ptrdiff_t>((std::min)(num_pass1, selected_indices.size())),
        [&](size_t a, size_t b) {
            const bool a_root =
                feasible[a].sig.coarse_archetype.rfind("cpu_conservative_root", 0) == 0 ||
                feasible[a].sig.coarse_archetype.rfind("gpu_multi_kernel", 0) == 0;
            const bool b_root =
                feasible[b].sig.coarse_archetype.rfind("cpu_conservative_root", 0) == 0 ||
                feasible[b].sig.coarse_archetype.rfind("gpu_multi_kernel", 0) == 0;
            if (a_root != b_root) {
                return !a_root;
            }
            return feasible[a].roofline_ns < feasible[b].roofline_ns;
        });

    return selected_indices;
}

}  // namespace

std::vector<ScheduleTree> filter_and_rank_candidates(std::vector<ScheduleTree> candidates,
                                                     const FuncGraphInfo &dag,
                                                     const TraceReport &trace,
                                                     int subgraph_id,
                                                     const Target &target,
                                                     const HardwareProfile &hw,
                                                     int keep_top_k,
                                                     uint64_t memory_limit_bytes,
                                                     const TuningConfig &tuning,
                                                     SubgraphPruneStats *stats_out) {
    const int k = (std::max)(1, keep_top_k);
    Subgraph fallback_sg;
    const Subgraph *sg = resolve_subgraph(dag, subgraph_id, &fallback_sg);

    std::vector<ScheduleTree> unique_inputs = deduplicate_candidates_by_hash(std::move(candidates));
    if (stats_out != nullptr) {
        *stats_out = SubgraphPruneStats{};
        stats_out->unique_count = static_cast<int>(unique_inputs.size());
    }

    std::vector<EvaluatedCandidate> feasible;
    feasible.reserve(unique_inputs.size());
    std::map<uint64_t, size_t> feasible_by_hash;

    std::map<std::string, int> reject_hist;

    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    for (auto &cand : unique_inputs) {
        const PruneDecision dec = evaluate_and_prune_subgraph(
            cand, dag, trace, subgraph_id, hw_model, memory_limit_bytes, tuning);

        if (!dec.feasible) {
            const std::string tag = dec.reject_reason.substr(0, dec.reject_reason.find(':'));
            reject_hist[tag]++;
            continue;
        }

        const uint64_t post_hash = cand.structural_hash();
        const bool is_gpu = sg ? candidate_uses_gpu(cand, *sg, dag, hw_model) : hw_model.caps.is_gpu;
        DiversitySignature sig = sg ?
                                     compute_diversity_signature(cand, dag, *sg, is_gpu, tuning.pruner) :
                                     DiversitySignature{"default", "default"};

        const int gpu_tb = is_gpu ? compute_gpu_block_tiebreak_score(cand, dag, sg, hw) : 0;
        const auto existing_it = feasible_by_hash.find(post_hash);
        if (existing_it == feasible_by_hash.end()) {
            feasible_by_hash[post_hash] = feasible.size();
            feasible.push_back(EvaluatedCandidate{
                std::move(cand), post_hash, dec.roofline_lower_bound_ns, gpu_tb, std::move(sig)});
        } else if (dec.roofline_lower_bound_ns < feasible[existing_it->second].roofline_ns) {
            feasible[existing_it->second].tree = std::move(cand);
            feasible[existing_it->second].roofline_ns = dec.roofline_lower_bound_ns;
            feasible[existing_it->second].gpu_tiebreak = gpu_tb;
            feasible[existing_it->second].sig = std::move(sig);
        }
    }

    for (const auto &[rtag, cnt] : reject_hist) {
        aslog(2) << "ProfileGuided [Phase 2]: subgraph " << subgraph_id
                 << " rejected " << cnt << " by " << rtag << "\n";
    }
    if (stats_out != nullptr) {
        stats_out->feasible_count = static_cast<int>(feasible.size());
        stats_out->reject_histogram = reject_hist;
    }

    if (feasible.empty()) {
        if (stats_out != nullptr) {
            stats_out->soft_fallback_used = true;
        }
        return build_soft_bounded_fallback_candidates(
            unique_inputs, dag, trace, subgraph_id,
            target, hw, hw_model, k, memory_limit_bytes, tuning);
    }

    std::sort(feasible.begin(), feasible.end(),
              [](const EvaluatedCandidate &a, const EvaluatedCandidate &b) {
                  if (a.roofline_ns != b.roofline_ns) {
                      return a.roofline_ns < b.roofline_ns;
                  }
                  if (a.gpu_tiebreak != b.gpu_tiebreak) {
                      return a.gpu_tiebreak > b.gpu_tiebreak;
                  }
                  return a.hash < b.hash;
              });

    if (static_cast<int>(feasible.size()) <= k) {
        std::vector<ScheduleTree> all_kept;
        all_kept.reserve(feasible.size());
        for (auto &ec : feasible) {
            if (stats_out != nullptr) {
                stats_out->selected_archetypes.push_back(ec.sig.coarse_archetype);
            }
            all_kept.push_back(std::move(ec.tree));
        }
        return all_kept;
    }

    const std::vector<size_t> selected_indices = select_diverse_top_k_indices(feasible, k);
    std::vector<ScheduleTree> result;
    result.reserve(selected_indices.size());
    for (size_t pos = 0; pos < selected_indices.size(); ++pos) {
        const size_t idx = selected_indices[pos];
        aslog(2) << "ProfileGuided [Phase 2]: subgraph " << subgraph_id << " cand #" << pos
                 << " archetype=" << feasible[idx].sig.coarse_archetype
                 << " roofline_ms=" << (feasible[idx].roofline_ns * 1e-6) << "\n";
        if (stats_out != nullptr) {
            stats_out->selected_archetypes.push_back(feasible[idx].sig.coarse_archetype);
        }
        result.push_back(std::move(feasible[idx].tree));
    }
    return result;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
