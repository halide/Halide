#include "synthesis/Candidates.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "schedule/Guards.h"
#include "schedule/State.h"
#include "synthesis/Legality.h"
#include "synthesis/Placement.h"
#include "synthesis/Reduction.h"
#include "synthesis/Tactics.h"
#include "synthesis/Tiling.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Phase 2 tactic seeding: `default_registry` moves proposed on the first `kTacticSeedCount`
// tier-1 candidates are inserted into tier 1 right after its first `kTacticInsertPos` entries,
// at most `kMaxTacticInsertions` of them.
constexpr size_t kTacticSeedCount = 4;
constexpr size_t kTacticInsertPos = 2;
constexpr int kMaxTacticInsertions = 8;

// Summarizes structural, dimensional, alignment, and reduction traits across all Funcs
// in `sg` to parameterize grammar enumeration.
// Inputs: `dag`, `sg`. Outputs: `SubgraphCharacteristics`. Side effects: none.
SubgraphCharacteristics inspect_subgraph(const FuncGraphInfo &dag, const Subgraph &sg) {
    SubgraphCharacteristics ch;
    if (!sg.func_indices.empty()) {
        ch.rep_func_idx = sg.func_indices.back();
    }
    ch.active_buffers = clamp_int(static_cast<int>(sg.func_indices.size()), 1, 8);

    ch.has_external_producers = !sg.external_producer_indices.empty();
    for (int idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[idx];
        if (node.preferred_reuse_lane_dim >= 0) {
            ch.has_reuse_axis = true;
        }
        if (node.is_output || node.is_structural_cut) {
            ch.rep_func_idx = idx;
        }
        if (node.root_bounds.size() >= 3) {
            ch.has_multi_pure_dims = true;
        }
        ch.lcm_qx = (std::min)(64, std::lcm(ch.lcm_qx, (std::max)(1, node.align_quantum_x)));
        ch.lcm_qy = (std::min)(64, std::lcm(ch.lcm_qy, (std::max)(1, node.align_quantum_y)));

        for (const EdgeFootprint &edge : node.incoming_edges) {
            if (!edge.is_pointwise && !edge.has_data_dependent_gather) {
                ch.has_stencil_edges = true;
            }
        }
        for (const StageAnalysis &sa : node.stages) {
            if (sa.has_transposed_access) {
                ch.has_transposed_access = true;
            }
            if (sa.has_rvar_bound_producer) {
                ch.has_rvar_bound_producer = true;
            }
            if (sa.rvars.empty()) {
                continue;
            }
            ch.has_reductions = true;
            if (sa.has_scatter_store) {
                ch.has_scatter = true;
            }
            AssocCheckInfo assoc = check_update_associativity(node, sa.stage_index);
            if (!assoc.associative || !assoc.all_binary_self_update) {
                continue;
            }
            for (const DimBound &rv : sa.rvars) {
                if (rv.extent_est >= 8) {
                    ch.has_associative_rdom = true;
                    if (rv.extent_est > ch.max_assoc_rvar_ext) {
                        ch.max_assoc_rvar_ext = rv.extent_est;
                        ch.min_assoc_pure_par = sa.pure_parallelism_est;
                    }
                }
            }
        }
    }

    const FuncNode &rep = dag.nodes[ch.rep_func_idx];
    if (!rep.root_bounds.empty()) {
        ch.rep_ext_x = (std::max)(int64_t{1}, rep.root_bounds[0].extent_est);
    }
    if (rep.root_bounds.size() >= 2) {
        ch.rep_ext_y = (std::max)(int64_t{1}, rep.root_bounds[1].extent_est);
    }

    if (sg.func_indices.size() >= 3) {
        for (size_t i = 0; i < sg.func_indices.size() && !ch.has_sibling_candidates; ++i) {
            const FuncNode &na = dag.nodes[sg.func_indices[i]];
            if (na.producers.empty()) {
                continue;
            }
            for (size_t j = i + 1; j < sg.func_indices.size(); ++j) {
                const FuncNode &nb = dag.nodes[sg.func_indices[j]];
                for (const std::string &p : na.producers) {
                    if (std::find(nb.producers.begin(), nb.producers.end(), p) != nb.producers.end()) {
                        ch.has_sibling_candidates = true;
                        break;
                    }
                }
            }
        }
    }

    return ch;
}

// Returns true when `locked_seed` is non-null and every non-extern, non-raw-wrapper Func
// in `sg` has Placement, Stages, and SplitFactors locked in `baseline`.
// Inputs: `dag`, `sg`, `baseline`, `locked_seed`. Outputs: bool. Side effects: none.
bool is_subgraph_fully_locked(const FuncGraphInfo &dag,
                              const Subgraph &sg,
                              const ScheduleTree &baseline,
                              const ScheduleTree *locked_seed) {
    if (locked_seed == nullptr) {
        return false;
    }
    constexpr uint32_t kFullStageLock =
        ScheduleLock::Placement | ScheduleLock::Stages | ScheduleLock::SplitFactors;
    const int n_nodes = static_cast<int>(dag.nodes.size());
    for (int f_idx : sg.func_indices) {
        if (f_idx < 0 || f_idx >= n_nodes) {
            continue;
        }
        const FuncNode &node = dag.nodes[f_idx];
        if (is_extern_func(node) || (node.is_wrapper && node.producers.empty())) {
            continue;
        }
        if (!baseline.funcs[f_idx].has_lock(kFullStageLock)) {
            return false;
        }
    }
    return true;
}

// Builds the final candidate pool up to `pool_cap` by taking Tier 1 candidates in order
// and deterministically sampling any remaining slots from Tier 2 via `(seed, subgraph_id)`.
// Inputs: `buckets`, `baseline`, `pool_cap`, `subgraph_id`, `seed`.
// Side effects: moves chosen trees out of `buckets` (or `baseline` if empty).
std::vector<ScheduleTree> select_prioritized_candidates(CandidateBuckets &buckets,
                                                        ScheduleTree &baseline,
                                                        int pool_cap,
                                                        int subgraph_id,
                                                        uint64_t seed) {
    std::vector<ScheduleTree> pool;
    pool.reserve((std::min)(static_cast<size_t>(pool_cap),
                            buckets.tier1.size() + buckets.tier2.size()));

    for (ScheduleTree &cand : buckets.tier1) {
        if (static_cast<int>(pool.size()) >= pool_cap) {
            break;
        }
        pool.push_back(std::move(cand));
    }

    const int remaining_slots = pool_cap - static_cast<int>(pool.size());
    if (remaining_slots > 0 && !buckets.tier2.empty()) {
        if (static_cast<int>(buckets.tier2.size()) <= remaining_slots) {
            for (ScheduleTree &cand : buckets.tier2) {
                pool.push_back(std::move(cand));
            }
        } else {
            std::vector<size_t> order(buckets.tier2.size());
            std::iota(order.begin(), order.end(), size_t{0});
            std::mt19937_64 rng(seed ^ (static_cast<uint64_t>(subgraph_id + 1) * 0x9E3779B97F4A7C15ULL));
            std::shuffle(order.begin(), order.end(), rng);
            order.resize(static_cast<size_t>(remaining_slots));
            std::sort(order.begin(), order.end());
            for (size_t idx : order) {
                pool.push_back(std::move(buckets.tier2[idx]));
            }
        }
    }

    if (pool.empty()) {
        pool.push_back(std::move(baseline));
    }
    return pool;
}

}  // namespace

// Legalizes `cand` (`apply_hardware_binding_and_legality`) and appends it to `buckets.tier1` (if `high_priority`) or
// `buckets.tier2` when its `structural_hash()` has not been seen yet.
// Inputs: `high_priority`, `dag`, `trace_ptr`, `target`, `hw`, `gtune`.
// Side effects: mutates/moves `cand` and inserts into `buckets`.
void emit_unique_candidate(ScheduleTree &cand,
                           bool high_priority,
                           const FuncGraphInfo &dag,
                           const TraceReport *trace_ptr,
                           const Target &target,
                           const HardwareProfile &hw,
                           const GrammarConfig &gtune,
                           CandidateBuckets &buckets) {
    apply_hardware_binding_and_legality(cand, dag, trace_ptr, target, hw, gtune);
    const uint64_t h = cand.structural_hash();
    if (!buckets.seen_hashes.insert(h).second) {
        return;
    }
    if (high_priority) {
        buckets.tier1.push_back(std::move(cand));
    } else {
        buckets.tier2.push_back(std::move(cand));
    }
}

ScheduleTree generate_baseline_schedule(const FuncGraphInfo &dag,
                                        const Target &target,
                                        const HardwareProfile &hw,
                                        const TuningConfig &tuning,
                                        const ScheduleTree *locked_seed) {
    ScheduleTree tree;
    const int n_funcs = static_cast<int>(dag.nodes.size());
    tree.funcs.resize(n_funcs);

    for (int i = 0; i < n_funcs; ++i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = tree.funcs[i];
        spec.func_index = i;
        spec.func_name = node.name;

        if (is_extern_func(node)) {
            spec.placement = PlacementKind::ComputeRoot;
            spec.lock_mask = ScheduleLock::All;
            continue;
        }

        if (locked_seed != nullptr && i < static_cast<int>(locked_seed->funcs.size()) &&
            locked_seed->funcs[i].lock_mask != ScheduleLock::None) {
            spec = locked_seed->funcs[i];
            spec.func_index = i;
            spec.func_name = node.name;
            if (!spec.has_lock(ScheduleLock::Stages) && spec.placement != PlacementKind::ComputeInline) {
                CPUCandidateConfig cpu_base;
                cpu_base.lattice_level = DominanceLatticeLevel::AllRoot;
                cpu_base.allow_inline = false;
                cpu_base.tile_y = 32;
                cpu_base.fuse_outer_parallel = false;
                GPUCandidateConfig gpu_base;
                gpu_base.lattice_level = DominanceLatticeLevel::AllRoot;
                gpu_base.allow_inline = false;
                apply_stage_schedules(spec, node, nullptr, target, hw, cpu_base, gpu_base, tuning.grammar);
            }
            continue;
        }

        const int64_t ops = total_node_alu_ops(node);
        const int inline_wrap_cap = (std::max)(16, tuning.grammar.max_inlined_ast_ops / 3);
        const bool inline_raw_buf_wrapper = can_inline_func(node) && node.is_wrapper && node.producers.empty();
        const bool inline_input_wrap = !any_outgoing_edge_has_gather(dag, node) &&
                                       is_pure_input_boundary_wrapper(dag, node, ops, inline_wrap_cap);
        const bool inline_trivial = inline_raw_buf_wrapper || inline_input_wrap ||
                                    (can_inline_func(node) &&
                                     ops <= inline_wrap_cap / 2 &&
                                     node.consumers.size() <= 1 &&
                                     all_outgoing_edges_pointwise(dag, node) &&
                                     !any_outgoing_edge_has_gather(dag, node));

        if (inline_trivial) {
            spec.placement = PlacementKind::ComputeInline;
        } else {
            spec = build_safe_root_func_spec(node, nullptr, target, hw, tuning.grammar);
        }
    }

    apply_hardware_binding_and_legality(tree, dag, nullptr, target, hw, tuning.grammar);
    return tree;
}

std::vector<ScheduleTree> enumerate_subgraph_candidates(const FuncGraphInfo &dag,
                                                        const TraceReport &trace,
                                                        int subgraph_id,
                                                        const Target &target,
                                                        const HardwareProfile &hw,
                                                        int max_candidates,
                                                        uint64_t seed,
                                                        const TuningConfig &tuning,
                                                        const ScheduleTree *locked_seed,
                                                        const ScheduleTree *precomputed_baseline) {
    ScheduleTree baseline = precomputed_baseline != nullptr ?
                                *precomputed_baseline :
                                generate_baseline_schedule(dag, target, hw, tuning, locked_seed);
    Subgraph fallback_sg;
    const Subgraph *sg_ptr = resolve_subgraph(dag, subgraph_id, &fallback_sg);
    if (dag.nodes.empty() || sg_ptr == nullptr || sg_ptr->func_indices.empty()) {
        return {baseline};
    }
    const Subgraph &sg = *sg_ptr;
    if (is_subgraph_fully_locked(dag, sg, baseline, locked_seed)) {
        return {baseline};
    }

    const int pool_cap = (std::max)(8, (std::max)(1, max_candidates) * 4);
    const TraceReport *trace_ptr = trace.trace_succeeded ? &trace : nullptr;
    const SubgraphCharacteristics ch = inspect_subgraph(dag, sg);

    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    CandidateBuckets buckets;
    {
        ScheduleTree base_copy = baseline;
        emit_unique_candidate(
            base_copy, /*high_priority=*/true, dag, trace_ptr, target, hw, tuning.grammar, buckets);
    }

    if (hw_model.caps.is_gpu) {
        enumerate_gpu_subgraph_candidates(
            dag, trace_ptr, sg, ch, baseline, target, hw_model, tuning.grammar, buckets);
    } else {
        enumerate_cpu_subgraph_candidates(
            dag, trace_ptr, sg, ch, baseline, target, hw_model, tuning.grammar, buckets);
    }

    // Apply declarative `TacticRegistry::default_registry()` macro-tactics (including `SME2`
    // streaming, `CUDA WMMA` & `x86 AMX` `MemoryType::Tile` contractions, `SlicePyramidHoist`,
    // `ScatterPrivatization`, and `GatherSplitCone`) across the leading subgraph seeds so
    // hardware-capability tactics enter Phase 2 pools directly without hardcoded target loops.
    if (!buckets.tier1.empty()) {
        std::unordered_set<std::string> sg_func_names;
        for (int f_idx : sg.func_indices) {
            if (f_idx >= 0 && f_idx < static_cast<int>(dag.nodes.size())) {
                sg_func_names.insert(dag.nodes[f_idx].name);
            }
        }
        const size_t seed_count = (std::min)(kTacticSeedCount, buckets.tier1.size());
        std::vector<ScheduleTree> tactic_seeds(
            buckets.tier1.begin(), buckets.tier1.begin() + static_cast<ptrdiff_t>(seed_count));
        const TacticalContext tctx =
            TacticalContext{dag, trace_ptr, target, hw_model, tuning}.with_baseline(&baseline);
        int tactic_inserted = 0;
        for (const ScheduleTree &seed_cand : tactic_seeds) {
            if (tactic_inserted >= kMaxTacticInsertions) {
                break;
            }
            std::vector<ScheduleMove> moves =
                TacticRegistry::default_registry().propose_moves(tctx, seed_cand);
            for (ScheduleMove &mv : moves) {
                if (tactic_inserted >= kMaxTacticInsertions) {
                    break;
                }
                const bool touches_sg =
                    sg_func_names.count(mv.target_func) > 0 ||
                    std::any_of(mv.mutated_funcs.begin(), mv.mutated_funcs.end(),
                                [&](const std::string &fn) { return sg_func_names.count(fn) > 0; });
                if (!touches_sg) {
                    continue;
                }
                const size_t before_t1 = buckets.tier1.size();
                emit_unique_candidate(
                    mv.candidate, /*high_priority=*/true, dag, trace_ptr, target, hw,
                    tuning.grammar, buckets);
                if (buckets.tier1.size() > before_t1) {
                    ScheduleTree inserted = std::move(buckets.tier1.back());
                    buckets.tier1.pop_back();
                    const size_t ins_pos = (std::min)(buckets.tier1.size(), kTacticInsertPos + static_cast<size_t>(tactic_inserted));
                    buckets.tier1.insert(buckets.tier1.begin() + static_cast<ptrdiff_t>(ins_pos),
                                         std::move(inserted));
                    ++tactic_inserted;
                }
            }
        }
    }

    return select_prioritized_candidates(buckets, baseline, pool_cap, subgraph_id, seed);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
