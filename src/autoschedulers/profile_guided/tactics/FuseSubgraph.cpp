#include "tactics/TacticHelpers.h"

#include "analysis/Dataflow.h"
#include "analysis/Recompute.h"
#include "schedule/State.h"
#include "synthesis/Legality.h"
#include "synthesis/Storage.h"
#include "synthesis/Tiling.h"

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
    // Always inline zero-ALU single-load identity or constant-slice aliases (e.g. Halide's
    // `sum(...)` wrappers in `nl_means` or `deinterleaved(x, y, k)` in `camera_pipe`): inlining
    // does zero recomputation and eliminates redundant buffers and GPU barriers.
    if (is_zero_alu_alias(dag, node, /*allow_gpu_shared_hub_producer=*/preserve_gpu_hubs && hw_model.caps.is_gpu)) {
        return true;
    }
    int64_t stencil_area =
        max_outgoing_stencil_span(dag, node, 0) * max_outgoing_stencil_span(dag, node, 1);
    // On CPU (where barriers are free and recomputing a 6-tap Sobel across a 3x3 consumer window
    // is expensive), account for transitive stencil footprints through already-inlined pointwise
    // helpers (e.g. `Ix -> Ixx -> Sxx -> output` in `harris`). On GPU, preserve direct-hop
    // `SharedHubs` behavior so single-hub shared + register double-staging stays available.
    if (!hw_model.caps.is_gpu || !preserve_gpu_hubs) {
        int64_t eff_stencil_area = stencil_area;
        for (const auto &[c_idx, _] : read_sites) {
            if (c_idx < 0 || static_cast<size_t>(c_idx) >= dag.nodes.size() || sg_set.count(c_idx) == 0) {
                continue;
            }
            const FuncNode &cnode = dag.nodes[static_cast<size_t>(c_idx)];
            const std::vector<int64_t> unit_box(cnode.root_bounds.size(), 1);
            const std::vector<int64_t> ebox =
                compute_exact_producer_box_extents(dag, node, cnode, unit_box);
            int64_t area = 1;
            for (size_t d = 0; d < ebox.size() && d < 2; ++d) {
                area *= (std::max<int64_t>)(1, ebox[d]);
            }
            eff_stencil_area = (std::max)(eff_stencil_area, area);
        }
        stencil_area = eff_stencil_area;
    }
    auto is_blocking_resample = [&](const EdgeFootprint &ef) {
        if (ef.is_downsample) {
            return true;
        }
        if (!ef.is_upsample) {
            return false;
        }
        // On GPU, 1-tap coordinate interleaves (`select(x % 2 == 0, a(x/2, y), b(x/2, y))`)
        // evaluate only one branch per pixel and do not cause multi-tap bilinear blowup when
        // inlined into a shared-memory consumer (`demosaiced->output`).
        if (!hw_model.caps.is_gpu) {
            return true;
        }
        if (ef.call_site_count >= 2) {
            return true;
        }
        for (int64_t sp : ef.stencil_span_per_dim) {
            if (sp >= 2) {
                return true;
            }
        }
        return false;
    };
    auto has_resample_out = [&](const FuncNode &n) {
        for (const std::string &cname : n.consumers) {
            if (const FuncNode *cn = dag.find_node(cname)) {
                for (const EdgeFootprint &ef : cn->incoming_edges) {
                    if (ef.producer_name == n.name && is_blocking_resample(ef)) {
                        return true;
                    }
                }
            }
        }
        return false;
    };
    // Avoid transitive multi-tap stencil or upsample inlining (`s1 -> s2 -> s3`, e.g. separable
    // `unsharp_y -> unsharp` in `camera_pipe` or multi-octave `upsampled_k` in `interpolate`),
    // which multiplies work and explodes IR/NVPTX compile time exponentially.
    const bool is_multi_tap_or_resample =
        (stencil_area >= ttune.multi_consumer_stencil_min_area) || has_resample_out(node);
    if (is_multi_tap_or_resample) {
        for (const std::string &cname : node.consumers) {
            const FuncNode *cn = dag.find_node(cname);
            if (!cn) continue;
            // On GPU, a realized `ComputeRoot` kernel boundary stops transitive
            // multi-tap/resample chains in 1 hop (e.g. `downx_k -> downsampled_k` or
            // `downy -> gPyramid_k`), so only block when the consumer is not a separate root.
            if (hw_model.caps.is_gpu) {
                const FuncScheduleSpec *cs = cand.find_func(cname);
                if (cs != nullptr && cs->placement == PlacementKind::ComputeRoot) {
                    continue;
                }
            }
            const int64_t cons_area =
                max_outgoing_stencil_span(dag, *cn, 0) * max_outgoing_stencil_span(dag, *cn, 1);
            if (cons_area >= 2 || has_resample_out(*cn)) {
                return false;
            }
        }
    }
    int total_call_sites = 0;
    for (const std::string &cname : node.consumers) {
        if (const FuncNode *cn = dag.find_node(cname)) {
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name == node.name) {
                    total_call_sites += (std::max)(1, ef.call_site_count);
                }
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
    bool has_incoming_stencil = false;
    for (const EdgeFootprint &ef : node.incoming_edges) {
        const int64_t sx = ef.stencil_span_per_dim.size() >= 1 ? ef.stencil_span_per_dim[0] : 1;
        const int64_t sy = ef.stencil_span_per_dim.size() >= 2 ? ef.stencil_span_per_dim[1] : 1;
        if (sx > 1 || sy > 1 || ef.is_downsample) {
            has_incoming_stencil = true;
            break;
        }
    }
    bool has_cross_channel_out = false;
    for (const std::string &cname : node.consumers) {
        if (const FuncNode *cn = dag.find_node(cname)) {
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name != node.name) {
                    continue;
                }
                for (size_t d = 2; d < ef.stencil_span_per_dim.size(); ++d) {
                    if (ef.stencil_span_per_dim[d] > 1) {
                        has_cross_channel_out = true;
                        break;
                    }
                }
            }
        }
    }
    const bool high_fanout_hub =
        (static_cast<int>(node.consumers.size()) >= ttune.shared_hub_min_consumers);
    const bool multi_call_hub =
        (total_call_sites >= ttune.shared_hub_min_consumers &&
         ((stencil_area > 1 && has_incoming_stencil) || has_cross_channel_out ||
          alu >= ttune.gpu_inline_small_alu_ops));
    if (preserve_gpu_hubs && hw_model.caps.is_gpu &&
        (node.consumers.size() >= 2 || read_sites.size() >= 2 || multi_call_hub) &&
        (stencil_area > 1 || high_fanout_hub || multi_call_hub ||
         (read_sites.size() == 1 && alu >= ttune.gpu_inline_small_alu_ops / 2))) {
        return false;
    }
    const bool pw = (all_outgoing_edges_pointwise(dag, node) ||
                     (hw_model.caps.is_gpu && !has_resample_out(node) && total_call_sites == 1)) &&
                    (stencil_area <= 1);
    const int pw_max_fanout = hw_model.caps.is_gpu ? gtune.inline_max_fanout : 1;
    if (static_cast<int>(read_sites.size()) <= pw_max_fanout && pw &&
        alu <= gtune.max_inlined_ast_ops) {
        return true;
    }
    const int64_t small_alu_cap = hw_model.caps.is_gpu ?
                                      (std::max<int64_t>)(ttune.gpu_inline_small_alu_ops,
                                                          gtune.inline_small_alu_ops) :
                                      gtune.inline_small_alu_ops;
    const bool in_sg_pw = all_in_subgraph_edges_pointwise(dag, node, sg_set) && (stencil_area <= 1);
    const int64_t eff_alu_cap =
        ((stencil_area <= 1 || in_sg_pw) && num_func_stages(node) == 1) ?
            (std::max<int64_t>)(small_alu_cap, gtune.max_inlined_ast_ops / 3) :
            small_alu_cap;
    if (!hw_model.caps.is_gpu && stencil_area >= ttune.multi_consumer_stencil_min_area &&
        read_sites.size() >= 2 && alu > ttune.multi_consumer_stencil_inline_max_alu) {
        return false;
    }
    if (alu <= eff_alu_cap) {
        int eff_fanout = static_cast<int>(read_sites.size());
        if (eff_fanout > gtune.inline_max_fanout && stencil_area <= 1 &&
            eff_fanout < ttune.inline_max_realized_siblings) {
            // Two or three read sites attached to the same realized root host (e.g. `output` and
            // `equalize` fused into `output`) rarely hurt; 4+ realized sibling ComputeAt loops
            // (e.g. `deinterleaved` feeding 12 demosaic buffers in `camera_pipe`) each execute
            // their own loop nest and would duplicate upstream work + explode LLVM compile time.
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

// Attempts to fuse GPU producer `node` (`idx`) into root host `hnode` (`common_host`): first via
// thread-private `MemoryType::Register` at `inner_var` when zero cross-thread halo exists, and
// otherwise into liveness-packed `MemoryType::GPUShared` at `outer_var`.
bool try_fuse_gpu_producer_in_lattice(const TacticalContext &ctx,
                                      ScheduleTree &cand,
                                      int idx,
                                      const FuncNode &node,
                                      int common_host,
                                      const FuncNode &hnode,
                                      const FuncScheduleSpec &hspec,
                                      const std::vector<std::pair<int, int>> &read_sites,
                                      const std::string &outer_var,
                                      const std::string &inner_var,
                                      const std::vector<int64_t> &pbox,
                                      SharedMemoryLivenessArena &shared_arena) {
    const TacticsConfig &ttune = ctx.tuning.tactics;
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
                return true;
            }
        }
    }

    const int death = compute_gpu_shared_death_step(ctx.dag, cand, common_host, idx, read_sites);
    const int raw_align_m = compute_coprime_stride_modulus(
        node, pbox, /*is_gpu_shared=*/true, 1, ctx.hw_model.raw_profile, ctx.tuning.grammar);
    // Only emit power-of-two `align_storage` on `GPUShared` stencil buffers: Halide lowers
    // non-power-of-two `align_storage(x, m)` with symbolic block offsets into runtime 32-bit
    // integer divisions (`/ m`) and `2*m` padded strides inside the GPU shader.
    const int align_m = (raw_align_m > 1 && (raw_align_m & (raw_align_m - 1)) == 0) ? raw_align_m : 0;
    std::vector<int64_t> aligned_pbox = pbox;
    if (align_m > 1 && !aligned_pbox.empty() && aligned_pbox[0] > 0) {
        aligned_pbox[0] = ((aligned_pbox[0] + align_m - 1) / align_m) * align_m;
    }
    const uint64_t aligned_bytes = compute_box_bytes(node, aligned_pbox);
    if (aligned_bytes == 0 || !shared_arena.can_fit(common_host, idx, death, aligned_bytes) ||
        !attach_compute_at(cand, ctx.dag, idx, hnode.name, outer_var, MemoryType::GPUShared,
                           /*hoist_storage=*/false)) {
        return false;
    }

    GPUCandidateConfig sh_gcfg;
    sh_gcfg.bx = ttune.shared_merge_block_x;
    sh_gcfg.by = ttune.shared_merge_block_y;
    const auto [hbx, hby] = extract_effective_gpu_threads(hspec, sh_gcfg);
    sh_gcfg.bx = hbx;
    sh_gcfg.by = hby;
    for (const StageScheduleSpec &hst : hspec.stages) {
        for (const LoopBinding &lb : hst.bindings) {
            if (lb.annotation == LoopAnnotation::GPULane) {
                sh_gcfg.use_gpu_lanes = true;
                break;
            }
        }
        if (sh_gcfg.use_gpu_lanes) {
            break;
        }
    }
    if (hspec.tile_x >= hbx * 2 && hbx > 0 && !pbox.empty() && pbox[0] >= hbx * 2) {
        const int hcx = hspec.tile_x / hbx;
        if (hcx >= 2 && hcx <= ctx.tuning.grammar.max_register_tile_dim) {
            sh_gcfg.coarsen_x = hcx;
        }
    }
    apply_stage_schedules(cand.funcs[static_cast<size_t>(idx)], node, ctx.trace,
                          ctx.target, ctx.hw_model.raw_profile, CPUCandidateConfig{},
                          sh_gcfg, ctx.tuning.grammar, &pbox);
    if (align_m > 1 && !node.root_bounds.empty()) {
        align_and_order_storage(cand, idx, {}, node.root_bounds[0].var, align_m);
    }
    shared_arena.reserve(common_host, idx, death, aligned_bytes);
    return true;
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
            if (try_fuse_gpu_producer_in_lattice(
                    ctx, cand, idx, node, common_host, hnode, hspec, read_sites,
                    outer_var, inner_var, pbox, shared_arena)) {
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
                if (num_func_stages(node) == 1 && req_span_y >= 2 &&
                    req_span_y <= ctx.tuning.tactics.max_sliding_span_y) {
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
                    // in `compositing`): when the update has pure-invariant `RVar` control
                    // (`r.where(r[0] == ops(r[1]))`), attach at the row loop (`inner_var`) in
                    // `Stack` if a row fits so the switch hoists out of the entire `x` scanline;
                    // otherwise attach at the inner vector-tile loop `pg_xo` in `Stack`.
                    const int64_t sx = max_outgoing_stencil_span(ctx.dag, node, 0);
                    const int64_t sy = max_outgoing_stencil_span(ctx.dag, node, 1);
                    if (sx <= 1 && sy <= 1 && read_sites.size() == 1 &&
                        !any_outgoing_edge_has_gather(ctx.dag, node)) {
                        const bool has_inv_ctrl = any_stage(node, [](const StageAnalysis &sa) {
                            return sa.has_pure_invariant_rvar_control;
                        });
                        if (has_inv_ctrl) {
                            if (const auto rfp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], inner_var)) {
                                const std::vector<int64_t> rbox =
                                    compute_exact_producer_box_extents(ctx.dag, node, hnode, rfp->pure_box);
                                const uint64_t rbytes = compute_box_bytes(node, rbox);
                                if (rbytes > 0 && rbytes <= stack_budget &&
                                    attach_compute_at(cand, ctx.dag, idx, hnode.name, inner_var,
                                                      MemoryType::Stack, /*hoist_storage=*/false)) {
                                    retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                                                    DominanceLatticeLevel::SlidingRing, &rbox);
                                    active_l2[static_cast<size_t>(common_host)] += rbytes;
                                    changed = true;
                                    continue;
                                }
                            }
                        }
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
                                                    DominanceLatticeLevel::InnerSubtileComputeAt, &xbox);
                                    active_l2[static_cast<size_t>(common_host)] += xbytes;
                                    changed = true;
                                    continue;
                                }
                            }
                        }
                    }
                    // When a multi-stage producer has no vertical stencil overlap (`sy <= 1`, e.g.
                    // 1D horizontal blur or per-row accumulator `sum`/`sum$2` in `nl_means`) and
                    // its full tile height exceeds L2, compute directly at `inner_var` (1 row) so
                    // it stays on-chip instead of falling back to an SLC-spilling `ComputeRoot`.
                    if (sy <= 1 && read_sites.size() == 1 && !any_outgoing_edge_has_gather(ctx.dag, node) &&
                        active_l2[static_cast<size_t>(common_host)] + eff_ring_bytes > l2_budget) {
                        if (const auto rfp = compute_loop_footprint(hnode, ctx.trace, hspec.stages[0], inner_var)) {
                            const std::vector<int64_t> rbox =
                                compute_exact_producer_box_extents(ctx.dag, node, hnode, rfp->pure_box);
                            const uint64_t rbytes = compute_box_bytes(node, rbox);
                            if (rbytes > 0 && rbytes < eff_ring_bytes &&
                                active_l2[static_cast<size_t>(common_host)] + rbytes <= l2_budget) {
                                const MemoryType rmem = (rbytes <= stack_budget) ? MemoryType::Stack : MemoryType::Auto;
                                if (attach_compute_at(cand, ctx.dag, idx, hnode.name, inner_var,
                                                      rmem, /*hoist_storage=*/false)) {
                                    retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                                                    DominanceLatticeLevel::SlidingRing, &rbox);
                                    active_l2[static_cast<size_t>(common_host)] += rbytes;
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
                    std::vector<int64_t> slide_box = pbox;
                    if (slide_box.size() >= 2) {
                        slide_box[1] = 1;
                    }
                    retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                                    DominanceLatticeLevel::SlidingRing, &slide_box);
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
                                DominanceLatticeLevel::OuterTileComputeAt, &pbox);
                active_l2[static_cast<size_t>(common_host)] += pbox_bytes;
                changed = true;
            } else if (read_sites.size() == 1 &&
                       !any_outgoing_edge_has_gather(ctx.dag, node) &&
                       max_outgoing_stencil_span(ctx.dag, node, 1) <= 1 &&
                       !any_stage(node, [](const StageAnalysis &sa) {
                           return sa.has_scatter_store || sa.has_sequential_self_dep;
                       })) {
                // Full tile height exceeds per-core L2, but this producer has no vertical halo:
                // attach per-row inside its sole realized consumer's `y` loop (or at `hnode.inner_var`
                // when consumed directly by the host) so small-L2 CPUs keep it on-chip rather than
                // spilling a full-image `ComputeRoot` buffer to DRAM.
                const int sole_cidx = read_sites[0].first;
                const FuncNode *target_anc = &hnode;
                const FuncScheduleSpec *target_spec = &hspec;
                std::string target_var = inner_var;
                if (sole_cidx >= 0 && sole_cidx != common_host &&
                    static_cast<size_t>(sole_cidx) < ctx.dag.nodes.size()) {
                    const FuncNode &cn = ctx.dag.nodes[static_cast<size_t>(sole_cidx)];
                    const FuncScheduleSpec &cs = cand.funcs[static_cast<size_t>(sole_cidx)];
                    if ((cs.placement == PlacementKind::ComputeAt ||
                         cs.placement == PlacementKind::StoreAtComputeAt) &&
                        !cs.stages.empty() && cn.root_bounds.size() >= 2) {
                        const std::string &cy_var = cn.root_bounds[1].var;
                        const SimulatedStage csim = simulate_stage_loops(cn, ctx.trace, cs.stages[0]);
                        bool has_cy = false;
                        if (csim.valid) {
                            for (const SimulatedLoop &sl : csim.inner_to_outer) {
                                if (!sl.is_rvar && sl.var == cy_var &&
                                    sl.annotation == LoopAnnotation::Serial) {
                                    has_cy = true;
                                    break;
                                }
                            }
                        }
                        if (has_cy) {
                            target_anc = &cn;
                            target_spec = &cs;
                            target_var = cy_var;
                        }
                    }
                }
                if (!target_var.empty()) {
                    if (const auto rfp = compute_loop_footprint(*target_anc, ctx.trace, target_spec->stages[0], target_var)) {
                        std::vector<int64_t> anc_box = rfp->pure_box;
                        // Constrain `anc_box` by the consumer's tile box on outer dims (e.g. `x`).
                        if (target_anc != &hnode && !box_of[static_cast<size_t>(target_anc->topo_index)].empty()) {
                            const auto &cb = box_of[static_cast<size_t>(target_anc->topo_index)];
                            for (size_t d = 0; d < anc_box.size() && d < cb.size(); ++d) {
                                anc_box[d] = (std::min)(anc_box[d], cb[d]);
                            }
                        }
                        const std::vector<int64_t> rbox =
                            compute_exact_producer_box_extents(ctx.dag, node, *target_anc, anc_box);
                        const uint64_t rbytes = compute_box_bytes(node, rbox);
                        const bool truly_single_row = (rbox.size() < 2 || rbox[1] <= 1);
                        if (truly_single_row && rbytes > 0 && rbytes < pbox_bytes &&
                            active_l2[static_cast<size_t>(common_host)] + rbytes <= l2_budget) {
                            const MemoryType rmem = (rbytes <= stack_budget) ? MemoryType::Stack : MemoryType::Auto;
                            if (attach_compute_at(cand, ctx.dag, idx, target_anc->name, target_var,
                                                  rmem, /*hoist_storage=*/false)) {
                                retile_attached(cand.funcs[static_cast<size_t>(idx)], node, ctx,
                                                DominanceLatticeLevel::OuterTileComputeAt, &rbox);
                                box_of[static_cast<size_t>(idx)] = rbox;
                                active_l2[static_cast<size_t>(common_host)] += rbytes;
                                changed = true;
                            }
                        }
                    }
                }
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

// Factors `target_tasks` into a `(gx, gy)` 2D tile grid minimizing perimeter-to-area halo
// `(gx / w + gy / h)` while matching `target_tasks` exactly when composite so all cores stay busy.
std::pair<int, int> choose_balanced_tile_grid(int target_tasks, int64_t w, int64_t h, int64_t min_tile_x) {
    const int n = (std::max)(1, target_tasks);
    int best_gx = 1;
    int best_gy = n;
    double best_score = 1e30;
    const double dw = static_cast<double>((std::max<int64_t>)(1, w));
    const double dh = static_cast<double>((std::max<int64_t>)(1, h));
    for (int gx = 1; gx * gx <= n; ++gx) {
        if ((n % gx) != 0) {
            continue;
        }
        const int gy = n / gx;
        for (const auto &[cx, cy] : std::array<std::pair<int, int>, 2>{{{gx, gy}, {gy, gx}}}) {
            if (cx > 1 && w / cx < min_tile_x) {
                continue;
            }
            const double score = static_cast<double>(cx) / dw + static_cast<double>(cy) / dh;
            if (score < best_score) {
                best_score = score;
                best_gx = cx;
                best_gy = cy;
            }
        }
    }
    return {best_gx, best_gy};
}

// Detects deep linear 2D stencil chains (length >= 8, e.g. `stencil_chain`) on CPU and
// partitions them into L2-resident sliding-window chunks of `K` stages separated by `ComputeRoot`
// checkpoints tiled into coarse 2D tiles matching the physical core count so halo warm-up
// overhead stays small (< 10%) while eliminating most DRAM round-trips.
void propose_chunked_stencil_chain(const TacticalContext &ctx,
                                   const ScheduleTree &base_tree,
                                   const Subgraph &sg,
                                   std::vector<ScheduleMove> &out) {
    if (ctx.hw_model.caps.is_gpu || sg.func_indices.size() < 8) {
        return;
    }
    const std::set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    const int sink_idx = sg.func_indices.back();
    int cur = sink_idx;
    int inline_tail_idx = -1;
    std::vector<int> rev_chain;
    std::set<int> seen_chain;
    // Allow a 1-hop pointwise output wrapper (e.g. `stage_32 -> output` in `stencil_chain`),
    // inlining the wrapper producer into `output` so `output` serves as the final chunk head.
    if (cur >= 0 && static_cast<size_t>(cur) < ctx.dag.nodes.size()) {
        const FuncNode &sn = ctx.dag.nodes[static_cast<size_t>(cur)];
        if (!is_extern_func(sn) && sn.stages.size() == 1 && sn.stages[0].is_pure &&
            sn.root_bounds.size() == 2 && sn.incoming_edges.size() == 1) {
            const EdgeFootprint &ef0 = sn.incoming_edges[0];
            const FuncNode *pn0 = ctx.dag.find_node(ef0.producer_name);
            const int64_t sx0 = !ef0.stencil_span_per_dim.empty() ? ef0.stencil_span_per_dim[0] : 1;
            const int64_t sy0 = ef0.stencil_span_per_dim.size() >= 2 ? ef0.stencil_span_per_dim[1] : 1;
            if (pn0 && sg_set.count(pn0->topo_index) > 0 && !is_extern_func(*pn0) &&
                pn0->consumers.size() == 1 && pn0->stages.size() == 1 && pn0->stages[0].is_pure &&
                pn0->root_bounds.size() == 2 && sx0 <= 1 && sy0 <= 1 &&
                !ef0.has_data_dependent_gather && !ef0.is_downsample && !ef0.is_upsample) {
                rev_chain.push_back(sink_idx);
                seen_chain.insert(sink_idx);
                inline_tail_idx = pn0->topo_index;
                cur = -1;
                for (const EdgeFootprint &ef : pn0->incoming_edges) {
                    const FuncNode *pn = ctx.dag.find_node(ef.producer_name);
                    if (!pn || sg_set.count(pn->topo_index) == 0 || is_extern_func(*pn) ||
                        pn->consumers.size() != 1 || pn->stages.size() != 1 || !pn->stages[0].is_pure ||
                        pn->root_bounds.size() != 2 || ef.has_data_dependent_gather ||
                        ef.is_downsample || ef.is_upsample) {
                        continue;
                    }
                    const int64_t sx = !ef.stencil_span_per_dim.empty() ? ef.stencil_span_per_dim[0] : 1;
                    const int64_t sy = ef.stencil_span_per_dim.size() >= 2 ? ef.stencil_span_per_dim[1] : 1;
                    if (sx >= 2 || sy >= 2) {
                        cur = pn->topo_index;
                        break;
                    }
                }
            }
        }
    }
    while (cur >= 0 && static_cast<size_t>(cur) < ctx.dag.nodes.size() &&
           sg_set.count(cur) > 0 && seen_chain.insert(cur).second) {
        const FuncNode &cn = ctx.dag.nodes[static_cast<size_t>(cur)];
        if (is_extern_func(cn) || cn.stages.size() != 1 || !cn.stages[0].is_pure ||
            cn.root_bounds.size() != 2 || cn.root_bounds[0].extent_est < 128 ||
            cn.root_bounds[1].extent_est < 128) {
            break;
        }
        rev_chain.push_back(cur);
        int next_p = -1;
        for (const EdgeFootprint &ef : cn.incoming_edges) {
            const FuncNode *pn = ctx.dag.find_node(ef.producer_name);
            if (!pn || sg_set.count(pn->topo_index) == 0 || is_extern_func(*pn) ||
                pn->consumers.size() != 1 || pn->stages.size() != 1 || !pn->stages[0].is_pure ||
                pn->root_bounds.size() != 2 || ef.has_data_dependent_gather ||
                ef.is_downsample || ef.is_upsample) {
                continue;
            }
            const int64_t sx = !ef.stencil_span_per_dim.empty() ? ef.stencil_span_per_dim[0] : 1;
            const int64_t sy = ef.stencil_span_per_dim.size() >= 2 ? ef.stencil_span_per_dim[1] : 1;
            if (sx >= 2 || sy >= 2) {
                next_p = pn->topo_index;
                break;
            }
        }
        if (next_p < 0) {
            break;
        }
        cur = next_p;
    }
    if (rev_chain.size() < 8) {
        return;
    }
    std::vector<int> chain(rev_chain.rbegin(), rev_chain.rend());
    // Identify optional pure input boundary wrapper directly feeding `chain[0]` so it inlines cleanly.
    int boundary_wrap_idx = -1;
    {
        const FuncNode &head0 = ctx.dag.nodes[static_cast<size_t>(chain.front())];
        for (const std::string &pname : head0.producers) {
            const FuncNode *pn = ctx.dag.find_node(pname);
            if (pn && sg_set.count(pn->topo_index) > 0 && pn->consumers.size() == 1 &&
                can_inline_func(*pn) && pn->stages.size() == 1 &&
                (pn->has_boundary_clamp_select ||
                 is_pure_input_boundary_wrapper(ctx.dag, *pn, total_node_alu_ops(*pn), 64))) {
                boundary_wrap_idx = pn->topo_index;
                break;
            }
        }
    }

    const HardwareProfile &hw = ctx.hw_model.raw_profile;
    const int p_cores = (std::max)(4, hw.core_topology.performance_cores > 0 ?
                                          hw.core_topology.performance_cores :
                                          hw.core_topology.effective_threads());
    const FuncNode &sink_node = ctx.dag.nodes[static_cast<size_t>(chain.back())];
    const int64_t sink_w = sink_node.root_bounds[0].extent_est;
    const int64_t sink_h = sink_node.root_bounds[1].extent_est;
    const int64_t min_tile_x = static_cast<int64_t>((std::max)(4, natural_vector_lanes(sink_node, hw))) * 8;
    std::vector<std::pair<int, int>> grid_shapes;
    grid_shapes.push_back(choose_balanced_tile_grid(p_cores, sink_w, sink_h, min_tile_x));
    const auto double_grid = choose_balanced_tile_grid(p_cores * 2, sink_w, sink_h, min_tile_x);
    if (double_grid != grid_shapes.front()) {
        grid_shapes.push_back(double_grid);
    }
    const uint64_t l2_budget = tier_budget_bytes(ctx, MemoryTierId::L2);
    const double prio = ctx.tuning.tactics.local_rewrite_priority;
    const std::string &sink_name = sink_node.name;

    for (const auto &[gx, gy] : grid_shapes) {
        for (int chunk_size : {11, 8, 6}) {
            if (chunk_size >= static_cast<int>(chain.size())) {
                continue;
            }
            ScheduleTree cand = base_tree;
            std::set<std::string> mutated;
            if (inline_tail_idx >= 0) {
                const FuncNode &tn = ctx.dag.nodes[static_cast<size_t>(inline_tail_idx)];
                if (inline_func(cand, ctx.dag, inline_tail_idx)) {
                    mutated.insert(tn.name);
                }
            }
            if (boundary_wrap_idx >= 0) {
                const FuncNode &bn = ctx.dag.nodes[static_cast<size_t>(boundary_wrap_idx)];
                if (inline_func(cand, ctx.dag, boundary_wrap_idx)) {
                    mutated.insert(bn.name);
                }
            }

            bool valid_plan = true;
            for (int j = static_cast<int>(chain.size()) - 1; j >= 0 && valid_plan; j -= chunk_size) {
                const int head_idx = chain[static_cast<size_t>(j)];
                const FuncNode &hnode = ctx.dag.nodes[static_cast<size_t>(head_idx)];
                FuncScheduleSpec *hspec = cand.find_func(hnode.name);
                if (!hspec || hspec->has_lock(ScheduleLock::Placement) ||
                    hspec->has_lock(ScheduleLock::Stages)) {
                    valid_plan = false;
                    break;
                }
                clear_placement_anchors(*hspec);
                const int vec = (std::max)(4, natural_vector_lanes(hnode, hw));
                const int64_t w = hnode.root_bounds[0].extent_est;
                const int64_t h = hnode.root_bounds[1].extent_est;
                const int raw_tx = static_cast<int>((w + gx - 1) / gx);
                const int tx = (std::max)(vec * 2, ((raw_tx + vec - 1) / vec) * vec);
                const int ty = (std::max)(64, static_cast<int>((h + gy - 1) / gy));
                const std::string &hx = hnode.root_bounds[0].var;
                const std::string &hy = hnode.root_bounds[1].var;

                StageScheduleSpec hst;
                hst.stage_index = 0;
                hst.splits.push_back({hx, "pg_ch_xo", "pg_ch_xt", tx, TailStrategy::ShiftInwards, false});
                hst.splits.push_back({"pg_ch_xt", "pg_ch_xti", "pg_ch_xi", vec,
                                      hnode.round_up_safe ? TailStrategy::RoundUp : TailStrategy::ShiftInwards,
                                      false});
                hst.splits.push_back({hy, "pg_ch_yo", "pg_ch_yi", ty, TailStrategy::ShiftInwards, false});
                hst.fuses.push_back({"pg_ch_xo", "pg_ch_yo", "pg_ch_par"});
                hst.reorder_vars = {"pg_ch_xi", "pg_ch_xti", "pg_ch_yi", "pg_ch_par"};
                hst.bindings.push_back({"pg_ch_xi", LoopAnnotation::Vectorize, false});
                hst.bindings.push_back({"pg_ch_par", LoopAnnotation::Parallel, false});
                if (!tile_and_order_stage(cand, ctx.dag, head_idx, std::move(hst))) {
                    valid_plan = false;
                    break;
                }
                set_func_never_partition(cand, head_idx, true);
                if (FuncScheduleSpec *hfs = cand.find_func(hnode.name)) {
                    hfs->tile_x = tx;
                    hfs->tile_y = ty;
                }
                mutated.insert(hnode.name);

                const int lo = (std::max)(0, j - chunk_size + 1);
                uint64_t chunk_l2_bytes = 0;
                for (int i = j - 1; i >= lo; --i) {
                    const int p_idx = chain[static_cast<size_t>(i)];
                    const FuncNode &pnode = ctx.dag.nodes[static_cast<size_t>(p_idx)];
                    const int64_t span_y = (std::max<int64_t>)(2, max_outgoing_stencil_span(ctx.dag, pnode, 1));
                    int fold_f = 2;
                    while (fold_f < span_y + 1 && fold_f < ctx.tuning.tactics.max_sliding_fold) {
                        fold_f *= 2;
                    }
                    const uint64_t est_ring =
                        static_cast<uint64_t>(tx + static_cast<int>(span_y) * (j - i)) *
                        static_cast<uint64_t>(fold_f) *
                        static_cast<uint64_t>((std::max)(1, pnode.bytes_per_point));
                    if (chunk_l2_bytes + est_ring > l2_budget * 2) {
                        valid_plan = false;
                        break;
                    }
                    if (!attach_sliding_ring(cand, ctx.dag, p_idx, hnode.name, "pg_ch_par", "pg_ch_yi",
                                             std::string{}, /*fold_factor=*/0)) {
                        valid_plan = false;
                        break;
                    }
                    const int p_vec = (std::max)(4, natural_vector_lanes(pnode, hw));
                    StageScheduleSpec pst;
                    pst.stage_index = 0;
                    pst.splits.push_back({pnode.root_bounds[0].var, "pg_chp_xo", "pg_chp_xi", p_vec,
                                          TailStrategy::ShiftInwards, false});
                    pst.reorder_vars = {"pg_chp_xi", "pg_chp_xo", pnode.root_bounds[1].var};
                    pst.bindings.push_back({"pg_chp_xi", LoopAnnotation::Vectorize, false});
                    if (!tile_and_order_stage(cand, ctx.dag, p_idx, std::move(pst))) {
                        valid_plan = false;
                        break;
                    }
                    set_func_never_partition(cand, p_idx, true);
                    chunk_l2_bytes += est_ring;
                    mutated.insert(pnode.name);
                }
            }
            if (valid_plan && !mutated.empty() && cand.structural_hash() != base_tree.structural_hash()) {
                emit_move(out, "FuseSubgraph:ChunkedChain", sink_name, std::move(cand), sg.id,
                          std::move(mutated), prio,
                          "partitioned " + std::to_string(chain.size()) +
                              "-stage 2D stencil chain into " + std::to_string(chunk_size) +
                              "-stage L2 sliding-window chunks over " + std::to_string(gx) + "x" +
                              std::to_string(gy) + " coarse parallel tiles",
                          ScheduleLock::Placement | ScheduleLock::Storage | ScheduleLock::Stages);
            }
        }
    }
}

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
            StagingSpec wrap = build_edge_staging_spec(
                ctx, pnode, pspec->placement, *hnode, *hspec, std::move(shared_consumers), at_var,
                pbox, pbytes, is_gpu ? MemoryType::GPUShared : MemoryType::Stack);
            if (wrap_stage_edge(staged, ctx.dag, pnode.topo_index, std::move(wrap))) {
                mutated.insert(pnode.name);
                ++wrapped;
            }
        }
        if (wrapped > 0 && staged.structural_hash() != fused_tree.structural_hash()) {
            emit_move(out, "FuseSubgraph:CoScheduledSiblingStaging", host_name, std::move(staged),
                      sg.id, std::move(mutated), ctx.tuning.tactics.sibling_fusion_priority,
                      "co-staged shared operand tile in " +
                          (is_gpu ? std::string("GPUShared") : std::string("Stack")) +
                          " across compute_with sibling group anchored at " + host_name + "." + at_var,
                      ScheduleLock::Placement | ScheduleLock::Storage);
        }
    }
}

void propose_sibling_fusion(const TacticalContext &ctx,
                            const ScheduleTree &base_tree,
                            std::vector<ScheduleMove> &out) {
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
            emit_move(out, "FuseSubgraph:FuseSiblings", first_fn, cand, sg.id, std::move(mutated),
                      ctx.tuning.tactics.sibling_fusion_priority,
                      "fused sibling producer loops via compute_with to share input reads in one pass",
                      ScheduleLock::Placement);
            propose_coscheduled_sibling_staging(ctx, cand, sg, out);
        }
    }
}

// Whole-subgraph vertical producer-consumer lattice fusion and horizontal sibling `compute_with`
// fusion tactic parameterized purely over `ScheduleState` and `MemoryHierarchy` budgets.
class FuseSubgraphTactic final : public ScheduleTactic {
public:
    std::string_view name() const override {
        return "FuseSubgraph";
    }
    uint32_t triggers() const override {
        return TacticTrigger::Seed | TacticTrigger::GroupMerge | TacticTrigger::CegarPhase |
               TacticTrigger::LaunchBound | TacticTrigger::MemoryBound;
    }

    void propose(const TacticalContext &ctx,
                 const ScheduleTree &base_tree,
                 std::vector<ScheduleMove> &out) const override {
        const bool want_vertical =
            ctx.wants_seed() &&
            ((ctx.active_triggers & (TacticTrigger::Seed | TacticTrigger::GroupMerge)) != 0u ||
             (ctx.active_triggers & TacticTrigger::PhaseMask) == 0u);
        const bool want_siblings =
            (ctx.active_triggers & (TacticTrigger::Seed | TacticTrigger::LaunchBound |
                                    TacticTrigger::MemoryBound | TacticTrigger::CegarPhase)) != 0u;
        if (want_siblings && !want_vertical) {
            propose_sibling_fusion(ctx, base_tree, out);
            return;
        }
        if (!want_vertical) {
            return;
        }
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
                propose_chunked_stencil_chain(ctx, base_tree, sg, out);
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
        if (want_siblings) {
            propose_sibling_fusion(ctx, base_tree, out);
        }
    }
};

}  // namespace

std::unique_ptr<ScheduleTactic> make_fuse_subgraph_tactic() {
    return std::make_unique<FuseSubgraphTactic>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
