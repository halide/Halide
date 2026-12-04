#include "RuleGenerator.h"

#include "RuleHelpers.h"
#include "RuleLegality.h"
#include "RulePlacement.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <random>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

namespace {

struct SubgraphCharacteristics {
    bool has_stencil_edges = false;
    bool has_reductions = false;
    bool has_large_assoc_rdom = false;
    bool has_scatter = false;
    bool has_small_channels = false;
    bool has_sibling_candidates = false;
    int max_chain_depth = 1;
};

SubgraphCharacteristics inspect_subgraph(const DAGInfo &dag, const Subgraph &sg) {
    SubgraphCharacteristics ch;
    std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    std::map<int, int> depth;

    for (int idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[idx];
        int d = 1;
        for (const std::string &pname : node.producers) {
            const FuncNode *pn = dag.find_node(pname);
            if (pn && sg_set.count(pn->topo_index)) {
                d = (std::max)(d, depth[pn->topo_index] + 1);
            }
        }
        depth[idx] = d;
        ch.max_chain_depth = (std::max)(ch.max_chain_depth, d);

        if (node.prefers_interleaved_channels) {
            ch.has_small_channels = true;
        }
        for (const DimBound &rb : node.root_bounds) {
            if (!rb.is_rvar && rb.extent_est >= 3 && rb.extent_est <= 4 && node.root_bounds.size() >= 3) {
                ch.has_small_channels = true;
            }
        }
        for (const EdgeFootprint &edge : node.incoming_edges) {
            if (!edge.is_pointwise && !edge.has_data_dependent_gather) {
                ch.has_stencil_edges = true;
            }
        }
        for (const StageAnalysis &sa : node.stages) {
            if (!sa.rvars.empty()) {
                ch.has_reductions = true;
                if (sa.has_scatter_store || sa.motif == StageMotif::HistogramScatter) {
                    ch.has_scatter = true;
                }
                AssocCheckInfo assoc = check_update_associativity(node, sa.stage_index);
                if (assoc.associative && assoc.all_binary_self_update &&
                    sa.rvars.back().extent_est >= 16) {
                    ch.has_large_assoc_rdom = true;
                }
            }
        }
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

}  // namespace

ScheduleTree generate_baseline_schedule(const DAGInfo &dag,
                                        const Target &target,
                                        const HardwareProfile &hw,
                                        const PGASTuningConfig &tuning) {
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
            continue;
        }

        const int64_t ops = total_node_alu_ops(node);
        const bool inline_input_wrap = !target.has_gpu_feature() &&
                                       !any_outgoing_edge_has_gather(dag, node) &&
                                       is_pure_input_boundary_wrapper(dag, node, ops,
                                                                      tuning.grammar.input_wrapper_inline_max_ops);
        const bool inline_trivial = inline_input_wrap ||
                                    (can_inline_func(node) &&
                                     ops <= tuning.grammar.conservative_inline_max_ops &&
                                     node.consumers.size() <= 1 &&
                                     all_outgoing_edges_pointwise(dag, node) &&
                                     !any_outgoing_edge_has_gather(dag, node));

        if (inline_trivial) {
            spec.placement = PlacementKind::ComputeInline;
        } else {
            spec = build_safe_root_func_spec(node, nullptr, target, hw, tuning.grammar);
        }
    }

    apply_rule4_hardware_binding_and_legality(tree, dag, nullptr, target, hw, tuning.grammar);
    return tree;
}

std::vector<ScheduleTree> enumerate_subgraph_candidates(const DAGInfo &dag,
                                                        const TraceReport &trace,
                                                        int subgraph_id,
                                                        const Target &target,
                                                        const HardwareProfile &hw,
                                                        int max_candidates,
                                                        uint64_t seed,
                                                        const PGASTuningConfig &tuning) {
    ScheduleTree baseline = generate_baseline_schedule(dag, target, hw, tuning);
    Subgraph fallback_sg;
    const Subgraph *sg_ptr = resolve_subgraph(dag, subgraph_id, &fallback_sg);
    if (dag.nodes.empty() || sg_ptr == nullptr || sg_ptr->func_indices.empty()) {
        return {baseline};
    }
    const Subgraph &sg = *sg_ptr;

    const int pool_cap = (std::max)(8, (std::max)(1, max_candidates) * 4);
    const TraceReport *trace_ptr = trace.trace_succeeded ? &trace : nullptr;
    const SubgraphCharacteristics ch = inspect_subgraph(dag, sg);

    std::vector<ScheduleTree> tier1_candidates;
    std::vector<ScheduleTree> tier2_candidates;
    std::unordered_set<uint64_t> seen_hashes;

    auto emit_candidate = [&](ScheduleTree &cand, bool high_priority) {
        apply_rule4_hardware_binding_and_legality(cand, dag, trace_ptr, target, hw, tuning.grammar);
        uint64_t h = cand.structural_hash();
        if (seen_hashes.insert(h).second) {
            if (high_priority) {
                tier1_candidates.push_back(std::move(cand));
            } else {
                tier2_candidates.push_back(std::move(cand));
            }
        }
    };

    // Always seed candidate 0 with the pipeline baseline.
    {
        ScheduleTree base_copy = baseline;
        emit_candidate(base_copy, true);
    }

    if (target.has_gpu_feature()) {
        struct BlockTile {
            int bx;
            int by;
        };
        constexpr std::array<BlockTile, 6> kBlockTiles = {{
            {16, 16},
            {32, 8},
            {32, 4},
            {64, 2},
            {128, 1},
            {8, 8},
        }};
        constexpr std::array<std::pair<int, int>, 5> kCoarsenings = {{
            {1, 1},
            {2, 1},
            {2, 2},
            {4, 1},
            {4, 2},
        }};
        constexpr std::array<SubgraphPlacementMode, 3> kGpuModes = {{
            SubgraphPlacementMode::BalancedStrip,
            SubgraphPlacementMode::AggressiveFusion,
            SubgraphPlacementMode::ConservativeRoot,
        }};

        auto run_gpu_cfg = [&](const GPUCandidateConfig &gcfg, bool priority) {
            ScheduleTree cand = baseline;
            CPUCandidateConfig dummy_cpu;
            apply_rule1_placement_and_storage(cand, dag, trace_ptr, sg, target, hw, dummy_cpu, gcfg, tuning.grammar);
            emit_candidate(cand, priority);
        };

        // Tier 1: core GPU block tiles x placement modes + RDom variants.
        for (SubgraphPlacementMode mode : kGpuModes) {
            for (size_t t = 0; t < kBlockTiles.size(); ++t) {
                GPUCandidateConfig gcfg;
                gcfg.bx = kBlockTiles[t].bx;
                gcfg.by = kBlockTiles[t].by;
                gcfg.coarsen_x = 1;
                gcfg.coarsen_y = 1;
                gcfg.placement_mode = mode;
                run_gpu_cfg(gcfg, t < 3);
            }
        }

        if (ch.has_reductions) {
            for (int rf : {8, 16, 32}) {
                GPUCandidateConfig gcfg;
                gcfg.bx = 32;
                gcfg.by = 8;
                gcfg.placement_mode = SubgraphPlacementMode::BalancedStrip;
                gcfg.rdom_strategy = RDomStrategy::AtomicParallel;
                gcfg.rfactor_split = rf;
                run_gpu_cfg(gcfg, true);

                if (ch.has_large_assoc_rdom) {
                    gcfg.rdom_strategy = RDomStrategy::RFactorParallel;
                    run_gpu_cfg(gcfg, true);
                }
            }
        }

        // Tier 2: thread-coarsened variants for compute-dense stages.
        for (size_t c = 1; c < kCoarsenings.size(); ++c) {
            for (SubgraphPlacementMode mode : kGpuModes) {
                for (size_t t = 0; t < 4; ++t) {
                    GPUCandidateConfig gcfg;
                    gcfg.bx = kBlockTiles[t].bx;
                    gcfg.by = kBlockTiles[t].by;
                    gcfg.coarsen_x = kCoarsenings[c].first;
                    gcfg.coarsen_y = kCoarsenings[c].second;
                    gcfg.placement_mode = mode;
                    run_gpu_cfg(gcfg, c <= 2 && t < 2 && mode != SubgraphPlacementMode::ConservativeRoot);
                }
            }
        }
    } else {
        // CPU candidate grammar enumeration.
        auto run_cpu_cfg = [&](const CPUCandidateConfig &ccfg, bool priority) {
            ScheduleTree cand = baseline;
            GPUCandidateConfig dummy_gpu;
            apply_rule1_placement_and_storage(cand, dag, trace_ptr, sg, target, hw, ccfg, dummy_gpu, tuning.grammar);
            if (ccfg.enable_compute_with) {
                try_apply_sibling_compute_with(cand, dag, trace_ptr, sg);
            }
            emit_candidate(cand, priority);
        };

        constexpr std::array<int, 6> kTyValues = {{1, 4, 8, 16, 32, 64}};
        constexpr std::array<int, 3> kTxMults = {{1, 2, 4}};
        constexpr std::array<int, 3> kUnrollX = {{1, 2, 4}};
        const std::vector<int> &strip_heights = tuning.grammar.cpu_strip_heights;
        const std::vector<int> &cp_spans = tuning.grammar.checkpoint_spans;

        // Tier 1A: Balanced strip-fusion across configured strip heights & vector widths.
        for (int ty : strip_heights) {
            for (int vm : {1, 2}) {
                CPUCandidateConfig ccfg;
                ccfg.vec_width_mult = vm;
                ccfg.ty = ty;
                ccfg.fuse_outer_parallel = true;
                ccfg.placement_mode = SubgraphPlacementMode::BalancedStrip;
                run_cpu_cfg(ccfg, (ty == 16 || ty == 32) && vm == 1);
            }
        }

        // Tier 1B: Sliding-Window Ring Buffer (1D full-scanline strips & 2D L2 tiles).
        for (int ty : strip_heights) {
            if (ty < 8) {
                continue;
            }
            for (int vm : {1, 2}) {
                for (bool exp_fold : {false, true}) {
                    if (exp_fold && (!ch.has_stencil_edges || vm > 1 || ty > 64)) {
                        continue;
                    }
                    CPUCandidateConfig ccfg;
                    ccfg.vec_width_mult = vm;
                    ccfg.ty = ty;
                    ccfg.fuse_outer_parallel = true;
                    ccfg.placement_mode = SubgraphPlacementMode::SlidingWindow;
                    ccfg.enable_explicit_fold = exp_fold;
                    run_cpu_cfg(ccfg, ty == 32 || ty == 64);
                }
            }
        }
        if (dag.max_pyramid_depth == 0) {
            for (int tx_m : {3, 4}) {
                for (int ty : {128, 256}) {
                    CPUCandidateConfig ccfg;
                    ccfg.tx_mult = tx_m;
                    ccfg.ty = ty;
                    ccfg.tile_2d_l2 = true;
                    ccfg.interleave_channels = ch.has_small_channels;
                    ccfg.fuse_outer_parallel = true;
                    ccfg.placement_mode = SubgraphPlacementMode::SlidingWindow;
                    run_cpu_cfg(ccfg, true);
                }
            }
        }

        // Tier 1C: Deep Stencil Chain Checkpointing (L2-tiled & full-row large-strip checkpoints).
        if (ch.max_chain_depth >= 6) {
            for (int span : cp_spans) {
                for (bool tile_2d : {true, false}) {
                    if (tile_2d && dag.max_pyramid_depth > 0) {
                        continue;
                    }
                    for (int ty : {128, 256, 512}) {
                        if (!tile_2d && ty > 256) {
                            continue;
                        }
                        CPUCandidateConfig ccfg;
                        ccfg.vec_width_mult = tile_2d ? 1 : 2;
                        ccfg.tx_mult = tile_2d ? 3 : 1;
                        ccfg.ty = ty;
                        ccfg.tile_2d_l2 = tile_2d;
                        ccfg.fuse_outer_parallel = true;
                        ccfg.placement_mode = SubgraphPlacementMode::CheckpointedChain;
                        ccfg.checkpoint_span = span;
                        run_cpu_cfg(ccfg, true);
                    }
                }
            }
        }

        // Tier 1D: Aggressive Micro-Tile / Register-Blocked Fusion (conv_layer, GEMM, dense math).
        for (int ux : kUnrollX) {
            for (int ty : {4, 8, 16, 1}) {
                CPUCandidateConfig ccfg;
                ccfg.tx_mult = ux;
                ccfg.unroll_x = ux;
                ccfg.ty = ty;
                ccfg.unroll_y = (ty <= 4 && ty >= 2);
                ccfg.fuse_outer_parallel = true;
                ccfg.placement_mode = SubgraphPlacementMode::AggressiveFusion;
                run_cpu_cfg(ccfg, ux >= 2 && ty == 4);
            }
        }

        // Tier 1E: Interleaved / Cross-Channel Unrolled RGB/RGBA (`c` inner-unrolled + 1x/2x SIMD).
        if (ch.has_small_channels) {
            for (SubgraphPlacementMode mode : {SubgraphPlacementMode::SlidingWindow,
                                               SubgraphPlacementMode::BalancedStrip}) {
                for (int vm : {1, 2}) {
                    for (int ty : {16, 32, 64}) {
                        CPUCandidateConfig ccfg;
                        ccfg.vec_width_mult = vm;
                        ccfg.ty = ty;
                        ccfg.interleave_channels = true;
                        ccfg.fuse_outer_parallel = false;
                        ccfg.placement_mode = mode;
                        run_cpu_cfg(ccfg, true);
                    }
                }
            }
        }

        // Tier 1F: Reduction (RDom) Variants — rfactor, atomic, and register-blocked accumulators.
        if (ch.has_reductions) {
            int rep_idx = sg.func_indices.front();
            for (int f_idx : sg.func_indices) {
                if (dag.nodes[f_idx].stages.size() > 1) {
                    rep_idx = f_idx;
                    break;
                }
            }
            const int rep_v = natural_vector_lanes(dag.nodes[rep_idx], target, hw);

            if (ch.has_large_assoc_rdom) {
                for (int rf : {4, 8, rep_v}) {
                    if (rf < 2) {
                        continue;
                    }
                    for (SubgraphPlacementMode mode : {SubgraphPlacementMode::BalancedStrip,
                                                       SubgraphPlacementMode::ConservativeRoot}) {
                        CPUCandidateConfig ccfg;
                        ccfg.ty = 32;
                        ccfg.placement_mode = mode;
                        ccfg.rdom_strategy = RDomStrategy::RFactorParallel;
                        ccfg.rfactor_split = rf;
                        run_cpu_cfg(ccfg, true);
                    }
                }
            }

            if (ch.has_scatter) {
                for (SubgraphPlacementMode mode : {SubgraphPlacementMode::BalancedStrip,
                                                   SubgraphPlacementMode::ConservativeRoot}) {
                    CPUCandidateConfig ccfg;
                    ccfg.ty = 16;
                    ccfg.placement_mode = mode;
                    ccfg.rdom_strategy = RDomStrategy::AtomicParallel;
                    run_cpu_cfg(ccfg, true);
                }
            }
        }

        // Tier 1G: Sibling compute_with fusion when independent stages share a producer.
        if (ch.has_sibling_candidates) {
            for (SubgraphPlacementMode mode : {SubgraphPlacementMode::BalancedStrip,
                                               SubgraphPlacementMode::ConservativeRoot}) {
                for (int ty : {16, 32}) {
                    CPUCandidateConfig ccfg;
                    ccfg.ty = ty;
                    ccfg.placement_mode = mode;
                    ccfg.enable_compute_with = true;
                    run_cpu_cfg(ccfg, true);
                }
            }
        }

        // Tier 1H: Conservative ComputeRoot variants (all non-trivial stages individually parallel + SIMD).
        for (int ty : {16, 32, 64}) {
            CPUCandidateConfig ccfg;
            ccfg.ty = ty;
            ccfg.fuse_outer_parallel = true;
            ccfg.placement_mode = SubgraphPlacementMode::ConservativeRoot;
            run_cpu_cfg(ccfg, ty == 32);
        }

        // Tier 2: Orthogonal sweep across (Tx = tx_mult * V, unroll_x, Ty, placement_mode).
        for (SubgraphPlacementMode mode : {SubgraphPlacementMode::BalancedStrip,
                                           SubgraphPlacementMode::SlidingWindow,
                                           SubgraphPlacementMode::AggressiveFusion}) {
            for (int tx_m : kTxMults) {
                for (int ux : kUnrollX) {
                    if (ux > tx_m) {
                        continue;
                    }
                    for (int ty : kTyValues) {
                        CPUCandidateConfig ccfg;
                        ccfg.tx_mult = tx_m;
                        ccfg.unroll_x = ux;
                        ccfg.ty = ty;
                        ccfg.unroll_y = (ty == 4);
                        ccfg.fuse_outer_parallel = true;
                        ccfg.placement_mode = mode;
                        run_cpu_cfg(ccfg, false);
                    }
                }
            }
        }
    }

    // Assemble final candidate pool up to `pool_cap`, prioritizing Tier 1 archetypes
    // and deterministically sampling remaining diversity from Tier 2 via `seed`.
    std::vector<ScheduleTree> pool;
    pool.reserve((std::min)(static_cast<size_t>(pool_cap),
                            tier1_candidates.size() + tier2_candidates.size()));

    for (size_t i = 0; i < tier1_candidates.size() && static_cast<int>(pool.size()) < pool_cap; ++i) {
        pool.push_back(std::move(tier1_candidates[i]));
    }

    const int remaining_slots = pool_cap - static_cast<int>(pool.size());
    if (remaining_slots > 0 && !tier2_candidates.empty()) {
        if (static_cast<int>(tier2_candidates.size()) <= remaining_slots) {
            for (ScheduleTree &c : tier2_candidates) {
                pool.push_back(std::move(c));
            }
        } else {
            std::vector<size_t> order(tier2_candidates.size());
            for (size_t i = 0; i < order.size(); ++i) {
                order[i] = i;
            }
            std::mt19937_64 rng(seed ^ (static_cast<uint64_t>(subgraph_id + 1) * 0x9E3779B97F4A7C15ULL));
            std::shuffle(order.begin(), order.end(), rng);
            order.resize(static_cast<size_t>(remaining_slots));
            std::sort(order.begin(), order.end());
            for (size_t idx : order) {
                pool.push_back(std::move(tier2_candidates[idx]));
            }
        }
    }

    if (pool.empty()) {
        pool.push_back(std::move(baseline));
    }
    return pool;
}

ScheduleTree graft_subgraph_schedules(const DAGInfo &dag,
                                      const std::vector<ScheduleTree> &per_subgraph_trees) {
    const int n_funcs = static_cast<int>(dag.nodes.size());
    ScheduleTree grafted;
    grafted.funcs.resize(n_funcs);
    if (n_funcs == 0) {
        return grafted;
    }

    std::vector<uint8_t> assigned(n_funcs, 0);
    const size_t num_sg = (std::min)(dag.subgraphs.size(), per_subgraph_trees.size());

    for (size_t s = 0; s < num_sg; ++s) {
        const Subgraph &sg = dag.subgraphs[s];
        const ScheduleTree &src_tree = per_subgraph_trees[s];
        for (int f_idx : sg.func_indices) {
            if (f_idx < 0 || f_idx >= n_funcs) {
                continue;
            }
            const std::string &fname = dag.nodes[f_idx].name;
            if (f_idx < static_cast<int>(src_tree.funcs.size()) &&
                src_tree.funcs[f_idx].func_name == fname) {
                grafted.funcs[f_idx] = src_tree.funcs[f_idx];
                grafted.funcs[f_idx].func_index = f_idx;
                assigned[f_idx] = 1;
            } else if (const FuncScheduleSpec *found = src_tree.find_func(fname)) {
                grafted.funcs[f_idx] = *found;
                grafted.funcs[f_idx].func_index = f_idx;
                assigned[f_idx] = 1;
            }
        }
    }

    // Fallback for any function not explicitly listed in `dag.subgraphs[s].func_indices`.
    for (int i = 0; i < n_funcs; ++i) {
        if (assigned[i]) {
            continue;
        }
        const FuncNode &node = dag.nodes[i];
        const int sg_id = node.subgraph_id;
        if (sg_id >= 0 && sg_id < static_cast<int>(per_subgraph_trees.size())) {
            const ScheduleTree &src = per_subgraph_trees[sg_id];
            if (i < static_cast<int>(src.funcs.size()) && src.funcs[i].func_name == node.name) {
                grafted.funcs[i] = src.funcs[i];
                grafted.funcs[i].func_index = i;
                assigned[i] = 1;
            } else if (const FuncScheduleSpec *found = src.find_func(node.name)) {
                grafted.funcs[i] = *found;
                grafted.funcs[i].func_index = i;
                assigned[i] = 1;
            }
        }
        if (!assigned[i] && !per_subgraph_trees.empty()) {
            if (const FuncScheduleSpec *found = per_subgraph_trees[0].find_func(node.name)) {
                grafted.funcs[i] = *found;
                grafted.funcs[i].func_index = i;
                assigned[i] = 1;
            }
        }
        if (!assigned[i]) {
            grafted.funcs[i].func_index = i;
            grafted.funcs[i].func_name = node.name;
            grafted.funcs[i].placement = PlacementKind::ComputeRoot;
            grafted.funcs[i].tile_x = 1;
            grafted.funcs[i].tile_y = 1;
            grafted.funcs[i].unroll_factor = 1;
        }
    }

    // Verify cross-subgraph loop targets remain present on grafted consumers.
    for (int i = 0; i < n_funcs; ++i) {
        FuncScheduleSpec &spec = grafted.funcs[i];
        spec.func_index = i;
        spec.func_name = dag.nodes[i].name;
        if (spec.placement != PlacementKind::ComputeAt &&
            spec.placement != PlacementKind::StoreAtComputeAt) {
            continue;
        }

        const FuncNode *target_node = dag.find_node(spec.compute_at_func);
        bool target_ok = target_node != nullptr && !is_extern_func(*target_node);
        if (target_ok) {
            const FuncScheduleSpec &tspec = grafted.funcs[target_node->topo_index];
            if (tspec.placement == PlacementKind::ComputeInline) {
                target_ok = false;
            } else {
                bool found_comp = false;
                bool found_store = (spec.placement != PlacementKind::StoreAtComputeAt);
                int n_st = num_func_stages(*target_node);
                for (int s = 0; s < n_st; ++s) {
                    StageScheduleSpec empty_s;
                    empty_s.stage_index = s;
                    const StageScheduleSpec *s_ptr = &empty_s;
                    for (const StageScheduleSpec &cs : tspec.stages) {
                        if (cs.stage_index == s) {
                            s_ptr = &cs;
                            break;
                        }
                    }
                    SimulatedStage sim = simulate_stage_loops(*target_node, nullptr, *s_ptr);
                    for (const SimulatedLoop &sl : sim.inner_to_outer) {
                        if (sl.var == spec.compute_at_var) {
                            found_comp = true;
                        }
                        if (spec.placement == PlacementKind::StoreAtComputeAt &&
                            spec.store_at_func == spec.compute_at_func &&
                            sl.var == spec.store_at_var) {
                            found_store = true;
                        }
                    }
                }
                target_ok = found_comp && found_store;
            }
        }

        if (!target_ok) {
            spec.placement = PlacementKind::ComputeRoot;
            spec.compute_at_func.clear();
            spec.compute_at_var.clear();
            spec.store_at_func.clear();
            spec.store_at_var.clear();
            spec.hoist_storage = false;
            spec.fold_storage = std::nullopt;
            if (spec.memory_type == MemoryType::GPUShared || spec.memory_type == MemoryType::Stack) {
                spec.memory_type = MemoryType::Auto;
            }
        }
    }

    return grafted;
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
