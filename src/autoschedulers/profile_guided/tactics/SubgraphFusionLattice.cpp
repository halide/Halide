#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "schedule/State.h"
#include "synthesis/Legality.h"
#include "synthesis/Storage.h"
#include "synthesis/Tiling.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

bool is_sparse_work_reducing_producer(const FuncGraphInfo &dag,
                                      const FuncNode &node,
                                      const GrammarConfig &gtune) {
    if (gtune.sparse_inline_max_work_ratio <= 0.0 || node.consumers.empty() ||
        node.estimated_root_points < 64) {
        return false;
    }
    double total_evals = 0.0;
    for (const std::string &cname : node.consumers) {
        const FuncNode *cnode = dag.find_node(cname);
        if (!cnode || is_extern_func(*cnode)) {
            return false;
        }
        int sites = 0;
        for (const EdgeFootprint &ef : cnode->incoming_edges) {
            if (ef.producer_name != node.name) {
                continue;
            }
            const StageAnalysis *csa = find_stage_analysis(*cnode, ef.consumer_stage);
            if (csa && !csa->rvars.empty()) {
                return false;
            }
            sites += (std::max)(1, ef.call_site_count);
        }
        total_evals += static_cast<double>((std::max)(1, sites)) *
                       static_cast<double>((std::max<int64_t>)(1, cnode->estimated_root_points));
    }
    return total_evals <= gtune.sparse_inline_max_work_ratio *
                              static_cast<double>((std::max<int64_t>)(1, node.estimated_root_points));
}

bool all_in_subgraph_edges_pointwise(const FuncGraphInfo &dag,
                                     const FuncNode &producer,
                                     const std::set<int> &sg_set) {
    bool any = false;
    for (const std::string &cname : producer.consumers) {
        const FuncNode *cnode = dag.find_node(cname);
        if (!cnode || sg_set.count(cnode->topo_index) == 0) {
            continue;
        }
        for (const EdgeFootprint &ef : cnode->incoming_edges) {
            if (ef.producer_name != producer.name) {
                continue;
            }
            any = true;
            if (!ef.is_pointwise) {
                return false;
            }
        }
    }
    return any;
}

bool should_inline_in_lattice(const FuncGraphInfo &dag,
                              const ScheduleTree &cand,
                              const FuncNode &node,
                              const std::vector<std::pair<int, int>> &read_sites,
                              const std::set<int> &sg_set,
                              const HardwareModel &hw_model,
                              const TuningConfig &tuning,
                              bool allow_inline,
                              bool preserve_gpu_hubs = false) {
    const GrammarConfig &gtune = tuning.grammar;
    const TacticsConfig &ttune = tuning.tactics;
    if (!can_inline_func(node)) {
        return false;
    }
    const int64_t alu = total_node_alu_ops(node);
    if (is_sparse_work_reducing_producer(dag, node, gtune)) {
        return true;
    }
    if (hw_model.caps.is_gpu && read_sites.size() <= 2 && num_func_stages(node) == 1 &&
        alu <= gtune.max_inlined_ast_ops &&
        static_cast<uint64_t>((std::max<int64_t>)(0, node.estimated_root_bytes)) >=
            gtune.large_gpu_table_inline_bytes) {
        return true;
    }
    if (any_outgoing_edge_has_gather(dag, node)) {
        return false;
    }
    // Preserve transpose stages that read from a sequential recurrence (e.g. `blur -> transpose`
    // in `iir_blur`) so the recurrence can fuse into the transpose's parallel strips instead of
    // leaving a full-image strided root buffer.
    if (!hw_model.caps.is_gpu &&
        any_stage(node, [](const StageAnalysis &sa) { return sa.has_transposed_access; })) {
        for (const std::string &pname : node.producers) {
            if (const FuncNode *pnode = dag.find_node(pname);
                pnode != nullptr &&
                any_stage(*pnode, [](const StageAnalysis &sa) { return sa.has_sequential_self_dep; })) {
                return false;
            }
        }
    }
    // Avoid inlining a stage that performs an incoming data-dependent gather (e.g. a LUT lookup
    // like `equalize(x, y) = cdf(...)`) into a higher-rank broadcast consumer (`output(x, y, c)`),
    // which would repeat the indirect gather across every broadcast slice.
    const bool has_incoming_gather = std::any_of(
        node.incoming_edges.begin(), node.incoming_edges.end(),
        [](const EdgeFootprint &ef) { return ef.has_data_dependent_gather; });
    if (has_incoming_gather) {
        for (const std::string &cname : node.consumers) {
            if (const FuncNode *cn = dag.find_node(cname);
                cn != nullptr && cn->root_bounds.size() > node.root_bounds.size()) {
                return false;
            }
        }
    }
    if (!allow_inline) {
        if (hw_model.caps.is_gpu &&
            is_pure_input_boundary_wrapper(dag, node, alu, (std::max)(24, gtune.max_inlined_ast_ops / 2))) {
            return true;
        }
        return node.is_wrapper && node.producers.empty() && !node.has_boundary_clamp_select;
    }
    if (node.is_wrapper && node.producers.empty()) {
        return true;
    }
    if (is_pure_input_boundary_wrapper(dag, node, alu, (std::max)(24, gtune.max_inlined_ast_ops / 2))) {
        return true;
    }
    const int64_t stencil_area =
        max_outgoing_stencil_span(dag, node, 0) * max_outgoing_stencil_span(dag, node, 1);
    // Avoid transitive multi-tap stencil or upsample inlining (`s1 -> s2 -> s3`, e.g. separable
    // `unsharp_y -> unsharp` in `camera_pipe` or multi-octave `upsampled_k` in `interpolate`),
    // which multiplies work and explodes IR/NVPTX compile time exponentially.
    const bool is_multi_tap_or_resample =
        (stencil_area >= 3) ||
        std::any_of(node.consumers.begin(), node.consumers.end(), [&](const std::string &cname) {
            const FuncNode *cn = dag.find_node(cname);
            if (!cn) return false;
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name == node.name && (ef.is_upsample || ef.is_downsample)) {
                    return true;
                }
            }
            return false;
        });
    if (is_multi_tap_or_resample) {
        for (const std::string &cname : node.consumers) {
            const FuncNode *cn = dag.find_node(cname);
            if (!cn) continue;
            const FuncScheduleSpec *cs = cand.find_func(cname);
            const bool cons_inlined = (cs != nullptr && cs->placement == PlacementKind::ComputeInline);
            const int64_t cons_area =
                max_outgoing_stencil_span(dag, *cn, 0) * max_outgoing_stencil_span(dag, *cn, 1);
            bool cons_resamples = false;
            for (const std::string &gcname : cn->consumers) {
                if (const FuncNode *gcn = dag.find_node(gcname)) {
                    for (const EdgeFootprint &ef : gcn->incoming_edges) {
                        if (ef.producer_name == cn->name && (ef.is_upsample || ef.is_downsample)) {
                            cons_resamples = true;
                            break;
                        }
                    }
                }
            }
            if (cons_area >= 2 || cons_resamples) {
                return false;
            }
        }
    }
    // Inline pure single-consumer helpers feeding an unrolled mux-RVar update stage (e.g.
    // `layer_muxed -> blended` in `compositing`) so Halide constant-folds the `mux()` away.
    if (num_func_stages(node) == 1 && node.consumers.size() == 1 &&
        alu <= gtune.max_inlined_ast_ops) {
        if (const FuncNode *cn = dag.find_node(node.consumers[0]);
            cn != nullptr &&
            any_stage(*cn, [](const StageAnalysis &sa) { return sa.rvar_mux_branch_factor >= 2; })) {
            return true;
        }
    }
    if (preserve_gpu_hubs && hw_model.caps.is_gpu && node.consumers.size() >= 2 &&
        (stencil_area > 1 ||
         (read_sites.size() == 1 && alu >= ttune.gpu_inline_small_alu_ops / 2))) {
        return false;
    }
    const bool pw = all_outgoing_edges_pointwise(dag, node);
    const int pw_max_fanout = hw_model.caps.is_gpu ? gtune.inline_max_fanout : 1;
    if (static_cast<int>(read_sites.size()) <= pw_max_fanout && pw &&
        alu <= gtune.max_inlined_ast_ops) {
        return true;
    }
    const int64_t small_alu_cap = hw_model.caps.is_gpu ?
                                      (std::max<int64_t>)(ttune.gpu_inline_small_alu_ops,
                                                          gtune.inline_small_alu_ops) :
                                      gtune.inline_small_alu_ops;
    const bool in_sg_pw = all_in_subgraph_edges_pointwise(dag, node, sg_set);
    const int64_t eff_alu_cap =
        ((stencil_area <= 1 || in_sg_pw) && num_func_stages(node) == 1) ?
            (std::max<int64_t>)(small_alu_cap, gtune.max_inlined_ast_ops / 3) :
            small_alu_cap;
    if (alu <= eff_alu_cap) {
        int eff_fanout = static_cast<int>(read_sites.size());
        if (eff_fanout > gtune.inline_max_fanout) {
            // Multiple read sites attached to the same realized root host (e.g. `output` and
            // `equalize` fused into `output`) do not add extra root-level evaluations.
            const std::vector<int> sinks = resolve_group_sinks(dag, cand);
            std::set<int> distinct_hosts;
            for (const auto &[c_idx, _] : read_sites) {
                const int h = (c_idx >= 0 && static_cast<size_t>(c_idx) < sinks.size() &&
                               sinks[static_cast<size_t>(c_idx)] >= 0) ?
                                  sinks[static_cast<size_t>(c_idx)] :
                                  c_idx;
                distinct_hosts.insert(h);
            }
            eff_fanout = static_cast<int>(distinct_hosts.size());
        }
        if (eff_fanout <= gtune.inline_max_fanout) {
            return true;
        }
    }
    if (node.prefer_inline) {
        return true;
    }
    return false;
}

// Sweeps a subgraph in reverse topological order and attaches every unlocked producer to its
// consumer LCA at `target_level` (`OuterTileComputeAt` or `SlidingRing`), tracking `GPUShared`
// liveness via `SharedMemoryLivenessArena` and CPU L1/L2/Stack budgets via `MemoryHierarchy`.
// When `keep_high_fanout_root` is true (CPU), producers with >= 3 consumers stay at `ComputeRoot`
// with balanced per-core `tile_y` and sibling `compute_with` fusion to avoid redundant halo work
// on wide multi-branch diamond DAGs.
bool sweep_subgraph_lattice(const TacticalContext &ctx,
                            const Subgraph &sg,
                            DominanceLatticeLevel target_level,
                            bool allow_inline,
                            ScheduleTree &cand,
                            bool keep_high_fanout_root = false,
                            bool preserve_gpu_hubs = false) {
    const bool is_gpu = ctx.hw_model.caps.is_gpu;
    const TacticsConfig &ttune = ctx.tuning.tactics;
    const uint64_t shared_budget = tier_budget_bytes(ctx, MemoryTierId::GPUShared);
    const uint64_t stack_budget = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
    const uint64_t l2_budget = tier_budget_bytes(ctx, MemoryTierId::L2);
    const uint64_t l1_budget = tier_budget_bytes(ctx, MemoryTierId::L1D);

    const std::set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    const std::set<int> cut_set(sg.root_cut_func_indices.begin(), sg.root_cut_func_indices.end());
    std::vector<int> order = sg.func_indices;
    std::sort(order.begin(), order.end(), std::greater<int>());

    SharedMemoryLivenessArena shared_arena;
    shared_arena.reset(ctx.dag.nodes.size(), shared_budget);
    std::vector<uint64_t> active_l2(ctx.dag.nodes.size(), 0);
    // Reverse-topological propagated tile boxes so deep stencil chains accumulate exact halos
    // hop-by-hop rather than falling back to full root bounds on indirect producers.
    std::vector<std::vector<int64_t>> box_of(ctx.dag.nodes.size());
    const int sink_idx = sg.func_indices.back();
    bool changed = false;

    for (int idx : order) {
        if (idx < 0 || static_cast<size_t>(idx) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(idx)];
        FuncScheduleSpec &spec = cand.funcs[static_cast<size_t>(idx)];
        if (node.is_output || is_extern_func(node) || cut_set.count(idx) > 0 ||
            spec.has_lock(ScheduleLock::Placement)) {
            if (spec.placement == PlacementKind::ComputeRoot && !spec.stages.empty()) {
                std::string ov;
                std::string iv;
                if (find_root_host_anchors(node, ctx.trace, cand, is_gpu, &ov, &iv)) {
                    if (const auto fp = compute_loop_footprint(node, ctx.trace, spec.stages[0], ov)) {
                        box_of[static_cast<size_t>(idx)] = fp->pure_box;
                    }
                }
            }
            continue;
        }

        const auto read_sites = collect_effective_read_sites(ctx.dag, cand, idx);
        if (read_sites.empty()) {
            continue;
        }

        // Keep transpose stages reading a sequential recurrence at `ComputeRoot` on CPU so the
        // recurrence (`blur`) can fuse into the transpose's parallel L2-resident strips instead
        // of writing a full-image root buffer with cache-aliasing row stride.
        if (!is_gpu &&
            any_stage(node, [](const StageAnalysis &sa) { return sa.has_transposed_access; })) {
            bool has_seq_producer = false;
            for (const std::string &pname : node.producers) {
                if (const FuncNode *pnode = ctx.dag.find_node(pname);
                    pnode != nullptr &&
                    any_stage(*pnode, [](const StageAnalysis &sa) { return sa.has_sequential_self_dep; })) {
                    has_seq_producer = true;
                    break;
                }
            }
            if (has_seq_producer) {
                continue;
            }
        }

        const bool only_direct_sink = (read_sites.size() == 1 && read_sites[0].first == sink_idx);
        const bool is_shared_hub =
            (static_cast<int>(node.consumers.size()) >= ttune.shared_hub_min_consumers ||
             (node.consumers.size() == 2 &&
              total_node_alu_ops(node) > ctx.tuning.grammar.max_inlined_ast_ops / 2));
        if (!is_gpu && keep_high_fanout_root && is_shared_hub && !only_direct_sink) {
            if (spec.placement != PlacementKind::ComputeRoot) {
                materialize_root(cand, ctx.dag, ctx.trace, ctx.target, ctx.hw_model.raw_profile,
                                 ctx.tuning.grammar, idx);
            }
            if (!spec.has_lock(ScheduleLock::Stages) && node.root_bounds.size() >= 2) {
                const int eff_threads = (std::max)(1, ctx.hw_model.raw_profile.core_topology.effective_threads());
                const int waves = (std::max)(1, ttune.cpu_wave_tasks_per_thread);
                const int target_tasks = (std::max)(eff_threads * waves, 8);
                const int64_t ext_y = (std::max<int64_t>)(1, node.root_bounds[1].extent_est);
                const int ty = static_cast<int>(
                    std::clamp<int64_t>((ext_y + target_tasks - 1) / target_tasks, 4,
                                        (std::max)(4, ttune.max_tile_y_factor / 4)));
                CPUCandidateConfig rcfg;
                rcfg.lattice_level = DominanceLatticeLevel::AllRoot;
                rcfg.tile_y = ty;
                rcfg.fuse_outer_parallel = true;
                apply_stage_schedules(cand.funcs[static_cast<size_t>(idx)], node, ctx.trace,
                                      ctx.target, ctx.hw_model.raw_profile, rcfg,
                                      GPUCandidateConfig{}, ctx.tuning.grammar);
                const int nat_v = natural_vector_lanes(node, ctx.hw_model.raw_profile);
                if (nat_v >= 2 && !node.root_bounds.empty()) {
                    align_and_order_storage(cand, idx, {}, node.root_bounds[0].var, nat_v);
                }
                changed = true;
            }
            continue;
        }

        // A shared hub whose only realized consumer is the final sink fuses into the sink's
        // parallel tiles rather than being inlined across its consumers (preserving upstream
        // `read_sites` separation for multi-branch hubs).
        const bool fuse_sink_tail_hub = (!is_gpu && keep_high_fanout_root && is_shared_hub && only_direct_sink);
        if (!fuse_sink_tail_hub &&
            should_inline_in_lattice(ctx.dag, cand, node, read_sites, sg_set, ctx.hw_model, ctx.tuning,
                                     allow_inline, preserve_gpu_hubs)) {
            if (spec.placement != PlacementKind::ComputeInline && inline_func(cand, ctx.dag, idx)) {
                changed = true;
            }
            continue;
        }

        // Under `keep_high_fanout_root`, multi-consumer hubs (`consumers >= 2`) act as root
        // firewalls, so single-consumer 1-stage helpers up to `max_inlined_ast_ops` can be safely
        // inlined between hubs without exponential blowup (keeping multi-tap tail stages fused).
        const bool has_inc_gather = std::any_of(
            node.incoming_edges.begin(), node.incoming_edges.end(),
            [](const EdgeFootprint &ef) { return ef.has_data_dependent_gather; });
        if (!is_gpu && keep_high_fanout_root && allow_inline &&
            can_inline_func(node) && num_func_stages(node) == 1 && node.consumers.size() == 1 &&
            !any_outgoing_edge_has_gather(ctx.dag, node) && !has_inc_gather &&
            total_node_alu_ops(node) <= ctx.tuning.grammar.max_inlined_ast_ops) {
            const int64_t sx = max_outgoing_stencil_span(ctx.dag, node, 0);
            const int64_t sy = max_outgoing_stencil_span(ctx.dag, node, 1);
            if (sx <= 1 && sy <= 1) {
                if (spec.placement != PlacementKind::ComputeInline && inline_func(cand, ctx.dag, idx)) {
                    changed = true;
                }
                continue;
            }
        }

        // Resolve single common root host among all effective read sites.
        const std::vector<int> sinks = resolve_group_sinks(ctx.dag, cand);
        int common_host = -1;
        for (const auto &[c_idx, _] : read_sites) {
            if (c_idx < 0 || static_cast<size_t>(c_idx) >= sinks.size() || sinks[static_cast<size_t>(c_idx)] < 0) {
                common_host = -1;
                break;
            }
            const int h = sinks[static_cast<size_t>(c_idx)];
            if (common_host < 0) {
                common_host = h;
            } else if (common_host != h) {
                common_host = -1;
                break;
            }
        }
        if (common_host < 0 || common_host == idx || !nothing_anchored_to(cand, node.name)) {
            continue;
        }
        const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(common_host)];
        const FuncScheduleSpec &hspec = cand.funcs[static_cast<size_t>(common_host)];
        if (hspec.stages.empty()) {
            continue;
        }

        std::string outer_var;
        std::string inner_var;
        if (!find_root_host_anchors(hnode, ctx.trace, cand, is_gpu, &outer_var, &inner_var)) {
            continue;
        }
        const auto outer_fp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], outer_var);
        if (!outer_fp.has_value()) {
            continue;
        }
        if (box_of[static_cast<size_t>(common_host)].empty()) {
            box_of[static_cast<size_t>(common_host)] = outer_fp->pure_box;
        }
        std::vector<int64_t> pbox;
        for (const auto &[c_idx, _] : read_sites) {
            if (c_idx < 0 || static_cast<size_t>(c_idx) >= ctx.dag.nodes.size()) {
                continue;
            }
            const FuncNode &cnode = ctx.dag.nodes[static_cast<size_t>(c_idx)];
            const std::vector<int64_t> &cbox = !box_of[static_cast<size_t>(c_idx)].empty() ?
                                                   box_of[static_cast<size_t>(c_idx)] :
                                                   outer_fp->pure_box;
            const std::vector<int64_t> req =
                compute_exact_producer_box_extents(ctx.dag, node, cnode, cbox);
            if (pbox.empty()) {
                pbox = req;
            } else {
                for (size_t d = 0; d < pbox.size() && d < req.size(); ++d) {
                    pbox[d] = (std::max)(pbox[d], req[d]);
                }
            }
        }
        if (pbox.empty()) {
            pbox = compute_exact_producer_box_extents(ctx.dag, node, hnode, outer_fp->pure_box);
        }
        box_of[static_cast<size_t>(idx)] = pbox;
        const uint64_t pbox_bytes = compute_box_bytes(node, pbox);
        const uint64_t root_bytes = static_cast<uint64_t>((std::max<int64_t>)(1, node.estimated_root_bytes));

        // Footprint-invariance guard: never duplicate a full-domain producer per parallel task.
        if (pbox_bytes >= root_bytes && root_bytes > l1_budget) {
            continue;
        }

        if (is_gpu) {
            // Check thread-private per-thread `MemoryType::Register` fusion first when an inner
            // `GPUThread` anchor exists, the producer feeds the root host directly, and the
            // per-thread footprint fits `gpu_thread_local_max_bytes`.
            const uint64_t reg_cap = static_cast<uint64_t>((std::max)(16, ctx.tuning.grammar.gpu_thread_local_max_bytes));
            const bool direct_to_host = (read_sites.size() == 1 && read_sites[0].first == common_host);
            const bool is_boundary_wrap = is_pure_input_boundary_wrapper(
                ctx.dag, node, total_node_alu_ops(node), (std::max)(24, ctx.tuning.grammar.max_inlined_ast_ops / 2));
            if (direct_to_host && !inner_var.empty() && !is_boundary_wrap &&
                !any_outgoing_edge_has_gather(ctx.dag, node)) {
                const auto inner_fp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], inner_var);
                if (inner_fp.has_value()) {
                    const std::vector<int64_t> tbox =
                        compute_exact_producer_box_extents(ctx.dag, node, hnode, inner_fp->pure_box);
                    const uint64_t tbox_bytes = compute_box_bytes(node, tbox);
                    // Thread-private register promotion requires zero cross-thread halo along
                    // spatial dims (`tbox[d] <= inner_fp->pure_box[d]`) and, for multi-stage
                    // RDom producers (e.g. `bilateral_grid` histogram), zero stencil expansion
                    // along any dimension so shared-memory reuse wins instead of per-thread recompute.
                    bool thread_private = !tbox.empty();
                    for (size_t d = 0; d < (std::min)(size_t{2}, tbox.size()); ++d) {
                        const int64_t host_ext = d < inner_fp->pure_box.size() ? inner_fp->pure_box[d] : 1;
                        if (tbox[d] > host_ext) {
                            thread_private = false;
                            break;
                        }
                    }
                    const bool is_scatter = any_stage(node, [](const StageAnalysis &sa) {
                        return sa.has_scatter_store;
                    });
                    if (thread_private && is_scatter) {
                        for (size_t d = 2; d < tbox.size() && d < inner_fp->pure_box.size(); ++d) {
                            if (tbox[d] > inner_fp->pure_box[d] &&
                                max_outgoing_stencil_span(ctx.dag, node, static_cast<int>(d)) > 1) {
                                thread_private = false;
                                break;
                            }
                        }
                    }
                    if (thread_private && tbox_bytes > 0 && tbox_bytes <= reg_cap &&
                        attach_compute_at(cand, ctx.dag, idx, hnode.name, inner_var, MemoryType::Register,
                                          /*hoist_storage=*/false)) {
                        FuncScheduleSpec &ps = cand.funcs[static_cast<size_t>(idx)];
                        ps.bound_extents.clear();
                        const std::vector<std::string> pargs = get_pure_storage_args(node);
                        for (size_t d = 0; d < pargs.size() && d < tbox.size(); ++d) {
                            if (tbox[d] >= 1 && tbox[d] <= ttune.max_register_bound_extent) {
                                ps.bound_extents.push_back(BoundExtentSpec{pargs[d], static_cast<int>(tbox[d])});
                            }
                        }
                        GPUCandidateConfig reg_gcfg;
                        reg_gcfg.lattice_level = DominanceLatticeLevel::InnerSubtileComputeAt;
                        apply_stage_schedules(ps, node, ctx.trace, ctx.target,
                                              ctx.hw_model.raw_profile, CPUCandidateConfig{},
                                              reg_gcfg, ctx.tuning.grammar, &tbox);
                        changed = true;
                        continue;
                    }
                }
            }

            const int death = compute_gpu_shared_death_step(ctx.dag, cand, common_host, idx, read_sites);
            const int align_m = compute_coprime_stride_modulus(
                node, pbox, /*is_gpu_shared=*/true, 1, ctx.hw_model.raw_profile, ctx.tuning.grammar);
            std::vector<int64_t> aligned_pbox = pbox;
            if (align_m > 1 && !aligned_pbox.empty() && aligned_pbox[0] > 0) {
                aligned_pbox[0] = ((aligned_pbox[0] + align_m - 1) / align_m) * align_m;
            }
            const uint64_t aligned_bytes = compute_box_bytes(node, aligned_pbox);
            if (aligned_bytes > 0 && shared_arena.can_fit(common_host, idx, death, aligned_bytes) &&
                attach_compute_at(cand, ctx.dag, idx, hnode.name, outer_var, MemoryType::GPUShared,
                                  /*hoist_storage=*/false)) {
                GPUCandidateConfig sh_gcfg;
                sh_gcfg.bx = ctx.tuning.tactics.shared_merge_block_x;
                sh_gcfg.by = ctx.tuning.tactics.shared_merge_block_y;
                const auto [hbx, hby] = extract_effective_gpu_threads(hspec, sh_gcfg);
                sh_gcfg.bx = hbx;
                sh_gcfg.by = hby;
                apply_stage_schedules(cand.funcs[static_cast<size_t>(idx)], node, ctx.trace,
                                      ctx.target, ctx.hw_model.raw_profile, CPUCandidateConfig{},
                                      sh_gcfg, ctx.tuning.grammar, &pbox);
                if (align_m > 1 && !node.root_bounds.empty()) {
                    align_and_order_storage(cand, idx, {}, node.root_bounds[0].var, align_m);
                }
                shared_arena.reserve(common_host, idx, death, aligned_bytes);
                changed = true;
            }
        } else {
            const bool want_slide =
                (target_level == DominanceLatticeLevel::SlidingRing) &&
                !inner_var.empty() && node.root_bounds.size() >= 2 &&
                !any_stage(node, [](const StageAnalysis &sa) {
                    return sa.has_scatter_store || sa.has_sequential_self_dep;
                });
            if (want_slide) {
                int64_t req_span_y = max_outgoing_stencil_span(ctx.dag, node, 1);
                if (const auto inner_fp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], inner_var)) {
                    for (const auto &[c_idx, _] : read_sites) {
                        if (c_idx < 0 || static_cast<size_t>(c_idx) >= ctx.dag.nodes.size()) {
                            continue;
                        }
                        const FuncNode &cnode = ctx.dag.nodes[static_cast<size_t>(c_idx)];
                        const std::vector<int64_t> ybox =
                            compute_exact_producer_box_extents(ctx.dag, node, cnode, inner_fp->pure_box);
                        if (ybox.size() >= 2) {
                            req_span_y = (std::max)(req_span_y, ybox[1]);
                        }
                    }
                    // Also check direct transitive footprint to host so long chains cut before
                    // warm-up halo rows overwhelm narrow parallel strips.
                    const std::vector<int64_t> hybox =
                        compute_exact_producer_box_extents(ctx.dag, node, hnode, inner_fp->pure_box);
                    if (hybox.size() >= 2) {
                        req_span_y = (std::max)(req_span_y, hybox[1]);
                    }
                }
                int fold_f = 0;
                if (req_span_y >= 2 && req_span_y <= ctx.tuning.tactics.max_sliding_span_y) {
                    fold_f = 2;
                    while (fold_f < req_span_y + 1 && fold_f < ctx.tuning.tactics.max_sliding_fold) {
                        fold_f *= 2;
                    }
                    if (fold_f < req_span_y + 1 || node.root_bounds[1].extent_est <= fold_f * 2) {
                        fold_f = 0;
                    }
                }
                // For folded sliding rings, charge the resident ring buffer (`fold_f` rows) rather
                // than the full unfolded parallel strip so small-L2 CPUs can fuse deep stencil chains.
                uint64_t eff_ring_bytes = pbox_bytes;
                if (fold_f > 0 && pbox.size() >= 2 && pbox[1] > fold_f) {
                    eff_ring_bytes = (pbox_bytes * static_cast<uint64_t>(fold_f) +
                                      static_cast<uint64_t>(pbox[1]) - 1) /
                                     static_cast<uint64_t>(pbox[1]);
                } else if (fold_f == 0 && !inner_var.empty() && num_func_stages(node) >= 2) {
                    // For zero-halo multi-stage accumulators (`sx == 1, sy == 1`, e.g. `blended`
                    // in `compositing`), attach at the inner vector-tile loop `pg_xo` in `Stack`
                    // so reduction sweeps stay in L1/registers instead of full scanlines.
                    const int64_t sx = max_outgoing_stencil_span(ctx.dag, node, 0);
                    const int64_t sy = max_outgoing_stencil_span(ctx.dag, node, 1);
                    if (sx <= 1 && sy <= 1 && read_sites.size() == 1 &&
                        !any_outgoing_edge_has_gather(ctx.dag, node)) {
                        const SimulatedStage hsim = simulate_stage_loops(hnode, ctx.trace, hspec.stages[0]);
                        std::string xo_var;
                        if (hsim.valid) {
                            bool below_inner = false;
                            for (int k = static_cast<int>(hsim.inner_to_outer.size()) - 1; k >= 0; --k) {
                                const SimulatedLoop &sl = hsim.inner_to_outer[static_cast<size_t>(k)];
                                if (sl.var == inner_var) {
                                    below_inner = true;
                                    continue;
                                }
                                if (below_inner && !sl.is_rvar && sl.annotation == LoopAnnotation::Serial &&
                                    sl.var.find("pg_xo") == 0) {
                                    xo_var = sl.var;
                                    break;
                                }
                            }
                        }
                        if (!xo_var.empty()) {
                            if (const auto xfp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], xo_var)) {
                                const std::vector<int64_t> xbox =
                                    compute_exact_producer_box_extents(ctx.dag, node, hnode, xfp->pure_box);
                                const uint64_t xbytes = compute_box_bytes(node, xbox);
                                if (xbytes > 0 && xbytes <= stack_budget &&
                                    attach_compute_at(cand, ctx.dag, idx, hnode.name, xo_var,
                                                      MemoryType::Stack, /*hoist_storage=*/false)) {
                                    retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                                                    DominanceLatticeLevel::InnerSubtileComputeAt);
                                    active_l2[static_cast<size_t>(common_host)] += xbytes;
                                    changed = true;
                                    continue;
                                }
                            }
                        }
                    }
                }
                if (active_l2[static_cast<size_t>(common_host)] + eff_ring_bytes <= l2_budget &&
                    attach_sliding_ring(cand, ctx.dag, idx, hnode.name, outer_var, inner_var,
                                        fold_f > 0 ? node.root_bounds[1].var : std::string{}, fold_f)) {
                    retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                                    DominanceLatticeLevel::SlidingRing);
                    active_l2[static_cast<size_t>(common_host)] += eff_ring_bytes;
                    changed = true;
                    continue;
                }
            }
            // For `OuterTileComputeAt` (parallel-tile fusion), attach at `outer_var` (`pg_yo`/`pg_par`)
            // so intermediate stencils evaluate once per parallel tile rather than per scanline.
            const std::string &at_v = outer_var;
            const MemoryType mem = (pbox_bytes <= stack_budget) ? MemoryType::Stack : MemoryType::Auto;
            if (active_l2[static_cast<size_t>(common_host)] + pbox_bytes <= l2_budget &&
                attach_compute_at(cand, ctx.dag, idx, hnode.name, at_v, mem,
                                  /*hoist_storage=*/false)) {
                retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                                DominanceLatticeLevel::OuterTileComputeAt);
                active_l2[static_cast<size_t>(common_host)] += pbox_bytes;
                changed = true;
            }
        }
    }
    bool all_non_root_placed = true;
    for (int idx : order) {
        if (idx < 0 || static_cast<size_t>(idx) >= ctx.dag.nodes.size()) {
            continue;
        }
        const FuncNode &node = ctx.dag.nodes[static_cast<size_t>(idx)];
        const FuncScheduleSpec &spec = cand.funcs[static_cast<size_t>(idx)];
        if (node.is_output || is_extern_func(node) || cut_set.count(idx) > 0 ||
            spec.has_lock(ScheduleLock::Placement)) {
            continue;
        }
        if (spec.placement == PlacementKind::ComputeRoot) {
            all_non_root_placed = false;
            break;
        }
    }
    if (is_gpu && !allow_inline && !all_non_root_placed) {
        return false;
    }
    if (!is_gpu && keep_high_fanout_root) {
        try_apply_sibling_compute_with(cand, ctx.dag, ctx.trace, sg);
    }
    return changed;
}

// True when stage 0 of `spec` has a 2D outer X-tile split (more than one split on dim 0).
bool has_outer_x_tile_split(const FuncNode &node, const FuncScheduleSpec *spec) {
    if (spec == nullptr || spec->stages.empty() || node.root_bounds.empty()) {
        return false;
    }
    const std::string &x_var = node.root_bounds[0].var;
    int x_splits = 0;
    for (const SplitDirective &sp : spec->stages[0].splits) {
        if (sp.old_var == x_var || sp.old_var.find("pg_xtile") == 0) {
            ++x_splits;
        }
    }
    return x_splits >= 2;
}

// Whole-subgraph producer-consumer lattice fusion tactic parameterized purely over `ScheduleState`
// and `MemoryHierarchy` budgets, bridging multi-stage subgraphs in a single tactical step.
class SubgraphFusionLatticeTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "SubgraphFusionLattice";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GroupMerge;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool is_gpu = ctx.hw_model.caps.is_gpu;
        const double prio = ctx.tuning.tactics.local_rewrite_priority;

        for (const Subgraph &sg : ctx.dag.subgraphs) {
            if (ctx.target_subgraph_id >= 0 && sg.id != ctx.target_subgraph_id) {
                continue;
            }
            if (sg.func_indices.size() < 2) {
                continue;
            }
            const std::string &sink_name = ctx.dag.nodes[static_cast<size_t>(sg.func_indices.back())].name;
            auto try_variant = [&](DominanceLatticeLevel lvl, bool allow_inl, const std::string &desc,
                                   bool keep_high_fanout = false, bool preserve_gpu_hubs = false) {
                ScheduleTree cand = base_tree;
                if (sweep_subgraph_lattice(ctx, sg, lvl, allow_inl, cand, keep_high_fanout, preserve_gpu_hubs) &&
                    cand.structural_hash() != base_tree.structural_hash()) {
                    std::set<std::string> mutated;
                    for (int fi : sg.func_indices) {
                        if (fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size()) {
                            mutated.insert(ctx.dag.nodes[static_cast<size_t>(fi)].name);
                        }
                    }
                    const std::string tactic_label =
                        keep_high_fanout  ? (std::string(name()) + ":SharedCut") :
                        preserve_gpu_hubs ? (std::string(name()) + ":SharedHubs") :
                                            std::string(name());
                    emit_move(out, tactic_label, sink_name, std::move(cand), sg.id,
                              std::move(mutated), prio, desc,
                              ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
                }
            };

            if (is_gpu) {
                bool has_gpu_hubs = false;
                for (int fi : sg.func_indices) {
                    if (fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size() &&
                        ctx.dag.nodes[static_cast<size_t>(fi)].consumers.size() >= 2) {
                        has_gpu_hubs = true;
                        break;
                    }
                }
                if (!has_gpu_hubs ||
                    static_cast<int>(sg.func_indices.size()) <=
                        ctx.tuning.tactics.non_inlined_lattice_max_nodes) {
                    try_variant(DominanceLatticeLevel::OuterTileComputeAt, /*allow_inl=*/false,
                                "fused subgraph producers into liveness-packed GPUShared tiles without stencil inlining");
                }
                try_variant(DominanceLatticeLevel::OuterTileComputeAt, /*allow_inl=*/true,
                            "fused subgraph producers into liveness-packed GPUShared tiles and inlined pointwise helpers");
                if (has_gpu_hubs) {
                    try_variant(DominanceLatticeLevel::OuterTileComputeAt, /*allow_inl=*/true,
                                "fused multi-consumer GPU stencil hubs into GPUShared/Register while inlining single-consumer helpers",
                                /*keep_high_fanout=*/false, /*preserve_gpu_hubs=*/true);
                }
            } else {
                try_variant(DominanceLatticeLevel::SlidingRing, /*allow_inl=*/true,
                            "fused subgraph producers into L1/L2 sliding-window rings and inlined cheap helpers");
                try_variant(DominanceLatticeLevel::OuterTileComputeAt, /*allow_inl=*/true,
                            "fused subgraph producers into per-tile L1/L2 buffers");
                bool has_high_fanout = false;
                for (int fi : sg.func_indices) {
                    if (fi >= 0 && static_cast<size_t>(fi) < ctx.dag.nodes.size() &&
                        static_cast<int>(ctx.dag.nodes[static_cast<size_t>(fi)].consumers.size()) >=
                            ctx.tuning.tactics.shared_hub_min_consumers) {
                        has_high_fanout = true;
                        break;
                    }
                }
                const FuncNode &sink_node = ctx.dag.nodes[static_cast<size_t>(sg.func_indices.back())];
                const FuncScheduleSpec *sink_spec = base_tree.find_func(sink_name);
                const bool sink_is_1d_strip = !has_outer_x_tile_split(sink_node, sink_spec);
                if (has_high_fanout && sink_is_1d_strip) {
                    try_variant(DominanceLatticeLevel::OuterTileComputeAt, /*allow_inl=*/true,
                                "kept shared intermediates at root with sibling compute_with and fused tails",
                                /*keep_high_fanout=*/true);
                }
                if (static_cast<int>(sg.func_indices.size()) <=
                    ctx.tuning.tactics.non_inlined_lattice_max_nodes) {
                    try_variant(DominanceLatticeLevel::SlidingRing, /*allow_inl=*/false,
                                "materialized stencil intermediates as folded sliding rings without inlining");
                    try_variant(DominanceLatticeLevel::OuterTileComputeAt, /*allow_inl=*/false,
                                "staged boundary/stencil intermediates into per-tile L1/Stack buffers without inlining");
                }
                // Cascaded chain anchor (`P -> M -> C`): for multi-stage CPU subgraphs, attach
                // small single-consumer producers directly at their realized intermediate consumer's
                // inner loop (`M.pg_xo` / `M.y`) in L1/Stack rather than flattening everything onto
                // the single root sink (e.g. `camera_pipe` `corrected@curved.x`, `bilateral_grid`
                // `histogram@blurz.y`).
                if (sg.func_indices.size() >= 3) {
                    ScheduleTree chain_cand = base_tree;
                    if (sweep_subgraph_lattice(ctx, sg, DominanceLatticeLevel::SlidingRing,
                                               /*allow_inline=*/true, chain_cand)) {
                        const uint64_t l1_half = tier_budget_bytes(ctx, MemoryTierId::L1D) / 2;
                        const uint64_t stack_cap = tier_budget_bytes(ctx, MemoryTierId::CPUStack);
                        const uint64_t cascade_cap = (std::min)(l1_half, stack_cap);
                        std::set<std::string> cascaded;
                        for (int fi : sg.func_indices) {
                            if (fi < 0 || static_cast<size_t>(fi) >= ctx.dag.nodes.size()) {
                                continue;
                            }
                            const FuncNode &pnode = ctx.dag.nodes[static_cast<size_t>(fi)];
                            FuncScheduleSpec &ps = chain_cand.funcs[static_cast<size_t>(fi)];
                            if (pnode.is_output || is_extern_func(pnode) ||
                                (ps.placement != PlacementKind::ComputeAt &&
                                 ps.placement != PlacementKind::StoreAtComputeAt) ||
                                ps.has_lock(ScheduleLock::Placement) ||
                                !ps.stagings.empty() ||
                                !nothing_anchored_to(chain_cand, pnode.name) ||
                                any_outgoing_edge_has_gather(ctx.dag, pnode)) {
                                continue;
                            }
                            const auto rs = collect_effective_read_sites(ctx.dag, chain_cand, fi);
                            if (rs.size() != 1) {
                                continue;
                            }
                            const int m_idx = rs[0].first;
                            if (m_idx < 0 || m_idx == fi ||
                                static_cast<size_t>(m_idx) >= ctx.dag.nodes.size()) {
                                continue;
                            }
                            const FuncNode &mnode = ctx.dag.nodes[static_cast<size_t>(m_idx)];
                            const FuncScheduleSpec &ms = chain_cand.funcs[static_cast<size_t>(m_idx)];
                            if (mnode.stages.size() != 1 || !ms.stagings.empty() ||
                                (ms.placement != PlacementKind::ComputeAt &&
                                 ms.placement != PlacementKind::StoreAtComputeAt) ||
                                ms.stages.empty() || ms.compute_at_func == pnode.name) {
                                continue;
                            }
                            const SimulatedStage msim = simulate_stage_loops(mnode, ctx.trace, ms.stages[0]);
                            std::string m_inner;
                            if (msim.valid) {
                                for (const SimulatedLoop &sl : msim.inner_to_outer) {
                                    if (!sl.is_rvar && sl.annotation == LoopAnnotation::Serial) {
                                        m_inner = sl.var;
                                        break;
                                    }
                                }
                            }
                            if (m_inner.empty()) {
                                continue;
                            }
                            const auto mfp = compute_loop_footprint(mnode, ctx.trace, ms.stages[0], m_inner);
                            if (!mfp.has_value()) {
                                continue;
                            }
                            const std::vector<int64_t> pbox =
                                compute_exact_producer_box_extents(ctx.dag, pnode, mnode, mfp->pure_box);
                            const uint64_t pbytes = compute_box_bytes(pnode, pbox);
                            if (pbytes > 0 && pbytes <= cascade_cap &&
                                attach_compute_at(chain_cand, ctx.dag, fi, mnode.name, m_inner,
                                                  MemoryType::Stack, /*hoist_storage=*/false)) {
                                chain_cand.funcs[static_cast<size_t>(fi)].async_producer = false;
                                retile_attached(chain_cand.funcs[static_cast<size_t>(fi)], pnode, ctx,
                                                DominanceLatticeLevel::InnerSubtileComputeAt);
                                cascaded.insert(pnode.name);
                                cascaded.insert(mnode.name);
                            }
                        }
                        if (!cascaded.empty() && chain_cand.structural_hash() != base_tree.structural_hash()) {
                            emit_move(out, std::string(name()) + ":CascadedChain", sink_name,
                                      std::move(chain_cand), sg.id, std::move(cascaded), prio,
                                      "cascaded single-consumer producers into intermediate inner loops in L1/Stack",
                                      ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
                        }
                    }
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_subgraph_fusion_lattice_tactic() {
    return std::make_unique<SubgraphFusionLatticeTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
