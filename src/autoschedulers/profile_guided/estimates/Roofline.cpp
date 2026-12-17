// Roofline lower-bound estimator (Equation 5): recompute- and fanout-aware FLOPs, DRAM bytes,
// and parallel imbalance / launch overheads.

#include "estimates/Roofline.h"

#include "schedule/Simulation.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <unordered_set>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

double evaluate_roofline_work_f64_ns(const CostModelParams &costs,
                                     double alu_ops,
                                     double dram_bytes,
                                     double sync_ns = 0.0) {
    const double compute_ns =
        (std::max)(0.0, alu_ops) / (std::max)(1e-6, costs.sustained_alu_ops_per_ns);
    const double mem_ns =
        (std::max)(0.0, dram_bytes) / (std::max)(1e-6, costs.dram_bw_bytes_per_ns);
    return (std::max)(compute_ns, mem_ns) + sync_ns;
}

// Sums ALU operations, plus loads when `count_loads`, over every point of each stage's iteration
// domain (pure dims times RDom) of `node`. Pure function.
uint64_t total_func_ops(const FuncNode &node, bool count_loads) {
    if (node.stages.empty()) {
        return estimated_root_points_u64(node);
    }
    uint64_t total = 0;
    for (const auto &st : node.stages) {
        uint64_t pure_pts = 1ULL;
        if (!st.pure_dims.empty()) {
            for (const auto &d : st.pure_dims) {
                pure_pts = saturating_mul_u64(
                    pure_pts, static_cast<uint64_t>((std::max)(int64_t{1}, d.extent_est)));
            }
        } else {
            pure_pts = estimated_root_points_u64(node);
        }
        uint64_t rdom_pts = 1ULL;
        for (const auto &r : st.rvars) {
            rdom_pts = saturating_mul_u64(
                rdom_pts, static_cast<uint64_t>((std::max)(int64_t{1}, r.extent_est)));
        }
        const uint64_t stage_pts = saturating_mul_u64(pure_pts, rdom_pts);
        const int64_t ops = st.ops.total_alu_ops() + (count_loads ? st.ops.loads : 0);
        const uint64_t ops_per_pt = static_cast<uint64_t>((std::max)(int64_t{1}, ops));
        total = saturating_add_u64(total, saturating_mul_u64(stage_pts, ops_per_pt));
    }
    return (std::max)(uint64_t{1}, total);
}

bool stage_is_vectorized_or_threaded(const FuncScheduleSpec &spec, size_t stage_idx, bool is_gpu) {
    const StageScheduleSpec *st = find_stage_spec(spec, static_cast<int>(stage_idx));
    if (st == nullptr) {
        return false;
    }
    for (const auto &b : st->bindings) {
        if (b.annotation == LoopAnnotation::Vectorize) {
            return true;
        }
        if (is_gpu && (b.annotation == LoopAnnotation::GPUThread ||
                       b.annotation == LoopAnnotation::GPULane)) {
            return true;
        }
    }
    return false;
}

// Computes the effective FLOP/ALU throughput scaling factor relative to 32-bit SIMD/warp peak,
// accounting for scalarization, optional scatter/stride penalties, and narrow-type SIMD packing.
double compute_stage0_simd_penalty(const FuncNode &node,
                                   const FuncScheduleSpec &exec_spec,
                                   const TraceReport &trace,
                                   const HardwareProfile &hw,
                                   bool is_gpu,
                                   bool include_scatter_and_stride,
                                   const CostModelParams &costs) {
    const Type t = primary_type(node);
    const bool is_vec = stage_is_vectorized_or_threaded(exec_spec, 0, is_gpu);
    double vec_penalty = 1.0;
    if (!is_vec) {
        vec_penalty = is_gpu ?
                          static_cast<double>((std::max)(1, hw.gpu.warp_or_simdgroup_width)) :
                          static_cast<double>((std::max)(1, hw.simd.natural_lanes(t)));
    }

    if (include_scatter_and_stride) {
        for (const auto &st : node.stages) {
            if (st.has_scatter_store) {
                vec_penalty *= costs.histogram_simd_penalty;
                break;
            }
        }
        if (trace.trace_succeeded) {
            const auto tit = trace.func_summaries.find(node.name);
            if (tit != trace.func_summaries.end() && tit->second.inner_load_stride_abs > 1) {
                vec_penalty *= costs.strided_simd_penalty;
            }
        }
    }

    if (!is_gpu && is_vec) {
        if (t.is_int_or_uint() && t.bits() > 0 && t.bits() < 32) {
            // Narrow integer SIMD packs `32 / bits` lanes per register relative to FP32.
            vec_penalty *= static_cast<double>((std::max)(8, t.bits())) / 32.0;
        } else if (t.is_float() && t.bits() == 16 && hw.simd.fp16_native) {
            vec_penalty *= 0.5;
        }
    }
    return vec_penalty;
}

// Zeroes `est_roofline_ns` on `ComputeInline` Funcs in `sg` and adds the time to recompute each
// one to its enclosing realized host in `*inlined_ns_into_host`; returns the total.
//
// An inlined Func is re-evaluated at every use: `recompute_rho` times per point, compounding
// through chains of inlined Funcs. Each re-evaluation repeats its reads as well as its arithmetic,
// so it is charged ALU ops plus loads at the measured stencil rate
// (`sustained_alu_ops_per_ns`, calibrated in those units), not ALU ops at peak FP32. The reads
// matter most for resampling chains such as image pyramids: a bilinear upsample is two loads and
// three ops per point, re-evaluated 16 times per point of the level below for every inlined level.
// (A realized Func's own reads are charged once, on the memory side of its Roofline.)
double accumulate_inlined_host_ns(ScheduleTree &candidate,
                                  const FuncGraphInfo &dag,
                                  const TraceReport &trace,
                                  const Subgraph &sg,
                                  const SubgraphFootprintPlan &plan,
                                  const HardwareProfile &hw,
                                  bool is_gpu,
                                  const CostModelParams &costs,
                                  std::map<int, double> *inlined_ns_into_host) {
    double total_inline_ns = 0.0;
    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement != PlacementKind::ComputeInline) {
            continue;
        }
        spec->est_roofline_ns = 0.0;
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);
        const FuncScheduleSpec *exec_spec = spec;
        if (fp.root_host_idx >= 0 && static_cast<size_t>(fp.root_host_idx) < dag.nodes.size()) {
            if (const FuncScheduleSpec *hs = find_spec(candidate, dag.nodes[fp.root_host_idx])) {
                exec_spec = hs;
            }
        }
        const double work_ops = static_cast<double>(total_func_ops(node, /*count_loads=*/true));
        const double vec_penalty = compute_stage0_simd_penalty(
            node, *exec_spec, trace, hw, is_gpu, /*include_scatter_and_stride=*/false, costs);
        const double inline_ns =
            evaluate_roofline_work_f64_ns(costs, work_ops * fp.recompute_rho * vec_penalty, 0.0);
        (*inlined_ns_into_host)[fp.root_host_idx] += inline_ns;
        total_inline_ns += inline_ns;
    }
    return total_inline_ns;
}

// Estimates external input buffer DRAM bytes read by a `ComputeRoot` stage `node` that has no
// internal Func producers, bounded to `ptune.max_external_input_to_output_ratio` times output bytes.
uint64_t estimate_external_input_root_bytes(const FuncNode &node,
                                            const FuncGraphInfo &dag,
                                            const PrunerConfig &ptune) {
    uint64_t ext_root_bytes = 0;
    for (const auto &arg : dag.inferred_args) {
        if (!arg.is_input() || !arg.is_buffer()) {
            continue;
        }
        uint64_t pts = estimated_root_points_u64(node);
        if (!arg.argument_estimates.buffer_estimates.empty()) {
            pts = 1ULL;
            for (const auto &r : arg.argument_estimates.buffer_estimates) {
                if (const auto ce = as_const_int(r.extent)) {
                    pts = saturating_mul_u64(pts, static_cast<uint64_t>((std::max)(int64_t{1}, *ce)));
                }
            }
        }
        ext_root_bytes = saturating_add_u64(
            ext_root_bytes,
            saturating_mul_u64(pts, static_cast<uint64_t>((std::max)(1, arg.type.bytes()))));
    }
    const uint64_t max_reasonable_in = saturating_mul_u64(
        (std::max)(uint64_t{64}, estimated_root_bytes_u64(node)),
        ptune.max_external_input_to_output_ratio);
    ext_root_bytes = (std::min)(ext_root_bytes, max_reasonable_in);
    return ext_root_bytes > 0 ? ext_root_bytes : estimated_root_bytes_u64(node);
}

// Estimates total DRAM read + write bytes for `ComputeRoot` Func `f_idx` across its own
// realization write and all upstream `ComputeRoot` or external buffer reads. Pure function.
double estimate_root_func_dram_bytes(int f_idx,
                                     const FuncNode &node,
                                     const PerFuncFootprint &fp,
                                     const ScheduleTree &candidate,
                                     const FuncGraphInfo &dag,
                                     const std::unordered_set<int> &sg_set,
                                     const HardwareProfile &hw,
                                     bool is_gpu,
                                     const PrunerConfig &ptune) {
    double func_dram_bytes = static_cast<double>(estimated_root_bytes_u64(node));

    std::map<int, std::pair<uint64_t, uint64_t>> leaf_boxes;
    uint64_t ext_tile_bytes = 0;
    std::unordered_set<int> visited;
    collect_active_read_leaves(f_idx, fp.tile_x, fp.tile_y, candidate, dag,
                               &leaf_boxes, &ext_tile_bytes, &visited);

    bool any_root_leaf = false;
    double root_leaf_bytes = 0.0;
    for (const auto &[p_idx, box] : leaf_boxes) {
        (void)box;
        const FuncNode &pnode = dag.nodes[p_idx];
        const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
        const bool p_is_root =
            !sg_set.count(p_idx) || !pspec || pspec->placement == PlacementKind::ComputeRoot;
        if (!p_is_root) {
            continue;
        }
        any_root_leaf = true;
        const EdgeSpanInfo edge = summarize_edge(pnode, node);
        const uint64_t h_p = dim_extent_u64(pnode, 1);
        const double strip_halo_factor =
            (fp.tile_y < h_p && edge.span_y > 1) ?
                static_cast<double>(fp.tile_y + edge.span_y - 1) / static_cast<double>(fp.tile_y) :
                1.0;
        const double leaf_b =
            static_cast<double>(estimated_root_bytes_u64(pnode)) * (std::min)(2.0, strip_halo_factor);
        func_dram_bytes += leaf_b;
        root_leaf_bytes += leaf_b;
    }

    // Collect every subgraph node fused into `f_idx`'s kernel (both `ComputeInline` and
    // `ComputeAt`/`ComputeStoreAt` stages), plus any cross-subgraph `ComputeRoot` inputs they read.
    std::unordered_set<int> kernel_nodes = visited;
    std::unordered_set<int> kernel_root_leaves;
    {
        std::vector<int> work(kernel_nodes.begin(), kernel_nodes.end());
        for (const auto &[p_idx, box] : leaf_boxes) {
            (void)box;
            const FuncNode &pnode = dag.nodes[p_idx];
            const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
            const bool p_is_root =
                !sg_set.count(p_idx) || !pspec || pspec->placement == PlacementKind::ComputeRoot;
            if (p_is_root) {
                kernel_root_leaves.insert(p_idx);
            } else if (kernel_nodes.insert(p_idx).second) {
                work.push_back(p_idx);
            }
        }
        while (!work.empty()) {
            const int cur = work.back();
            work.pop_back();
            for (const std::string &pname : dag.nodes[cur].producers) {
                const auto pit = dag.name_to_index.find(pname);
                if (pit == dag.name_to_index.end()) {
                    continue;
                }
                const int p_idx = pit->second;
                const FuncNode &pnode = dag.nodes[p_idx];
                const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
                const bool p_is_root =
                    !sg_set.count(p_idx) || !pspec || pspec->placement == PlacementKind::ComputeRoot;
                if (p_is_root) {
                    if (kernel_root_leaves.insert(p_idx).second && !leaf_boxes.count(p_idx)) {
                        const double leaf_b = static_cast<double>(estimated_root_bytes_u64(pnode));
                        func_dram_bytes += leaf_b;
                        root_leaf_bytes += leaf_b;
                        any_root_leaf = true;
                    }
                } else if (kernel_nodes.insert(p_idx).second) {
                    work.push_back(p_idx);
                }
            }
        }
    }

    auto compute_contraction_reload_mult = [&]() -> double {
        // Contraction panel reload accounting: on outer-product contractions (`has_rvar_bound_producer`),
        // each threadblock / L2 tile re-streams operand panels across orthogonal output tiles;
        // cooperative `.in()` staging (`WrapEdge`) and 2D `(cx * cy)` register tiles divide reloads.
        bool has_rvar_operand = false;
        if (node.root_bounds.size() >= 2) {
            for (int s_idx : sg_set) {
                if (any_root_leaf && !kernel_nodes.count(s_idx)) {
                    continue;
                }
                for (const StageAnalysis &sa : dag.nodes[s_idx].stages) {
                    if (sa.has_rvar_bound_producer && sa.reuse_lane_dim >= 0 &&
                        sa.rvar_mux_branch_factor <= 1 &&
                        !sa.has_scatter_store && !sa.has_sequential_self_dep) {
                        has_rvar_operand = true;
                        break;
                    }
                }
                if (has_rvar_operand) {
                    break;
                }
            }
        }
        if (!has_rvar_operand) {
            return 1.0;
        }
        int staged_in_count = 0;
        int async_in_count = 0;
        int max_reg_tile = 1;
        auto count_stagings = [&](int idx, bool require_sg_consumer) {
            const FuncScheduleSpec *ss = find_spec(candidate, dag.nodes[idx]);
            if (!ss) {
                return;
            }
            if (!require_sg_consumer) {
                max_reg_tile = (std::max)(max_reg_tile, ss->unroll_factor);
                if (ss->placement == PlacementKind::ComputeAt &&
                    (ss->memory_type == MemoryType::GPUShared ||
                     ss->memory_type == MemoryType::GPUSharedAsync)) {
                    ++staged_in_count;
                    if (ss->memory_type == MemoryType::GPUSharedAsync) {
                        ++async_in_count;
                    }
                }
            }
            for (const StagingSpec &vn : ss->stagings) {
                if (vn.kind == StagingKind::SelfWrapRoot && vn.memory_type == MemoryType::Tile) {
                    ++staged_in_count;
                    const int tile_acc = (std::max)(1, vn.bx) * (std::max)(1, vn.reg_unroll_x) *
                                         (std::max)(1, vn.reg_unroll_y);
                    max_reg_tile = (std::max)(max_reg_tile, tile_acc);
                    continue;
                }
                if (vn.kind != StagingKind::WrapEdge) {
                    continue;
                }
                if (require_sg_consumer) {
                    bool targets_sg = false;
                    for (const std::string &cn : vn.consumer_funcs) {
                        if (const FuncNode *cnode = dag.find_node(cn);
                            cnode != nullptr && sg_set.count(cnode->topo_index)) {
                            targets_sg = true;
                            break;
                        }
                    }
                    if (!targets_sg) {
                        continue;
                    }
                }
                ++staged_in_count;
                if (vn.memory_type == MemoryType::GPUSharedAsync) {
                    ++async_in_count;
                }
            }
        };
        for (int s_idx : sg_set) {
            count_stagings(s_idx, /*require_sg_consumer=*/false);
        }
        for (int p_idx : kernel_root_leaves) {
            if (!sg_set.count(p_idx)) {
                count_stagings(p_idx, /*require_sg_consumer=*/true);
            }
        }
        const FuncScheduleSpec *root_spec = find_spec(candidate, node);
        const uint64_t trips = root_spec ?
                                   estimate_parallel_trips(node, *root_spec, fp.tile_x, fp.tile_y, is_gpu) :
                                   ptune.default_contraction_trips;
        const double ortho_blocks =
            std::clamp(std::sqrt(static_cast<double>((std::max)(uint64_t{1}, trips))),
                       1.0, ptune.max_orthogonal_operand_blocks);
        double reload_mult = 1.0;
        if (staged_in_count > 0) {
            const double overlap_discount = (async_in_count > 0) ? ptune.async_staging_overlap_discount : 1.0;
            const double dual_stage_div = (staged_in_count >= 2) ? 1.0 : ptune.single_operand_staging_penalty;
            reload_mult = ortho_blocks * overlap_discount * dual_stage_div /
                          std::sqrt(static_cast<double>((std::max)(1, max_reg_tile)));
        } else {
            const double unstaged_mult =
                (is_gpu && hw.gpu.unified_memory && max_reg_tile >= ptune.reg_unroll_archetype_small) ?
                    ptune.single_operand_staging_penalty :
                    ptune.unstaged_operand_reload_factor;
            reload_mult = ortho_blocks * unstaged_mult /
                          std::sqrt(static_cast<double>((std::max)(1, max_reg_tile)));
        }
        return (std::max)(1.0, reload_mult);
    };

    if (!any_root_leaf && (ext_tile_bytes > 0 || (node.is_output && !dag.inferred_args.empty()))) {
        double ext_bytes = static_cast<double>(estimate_external_input_root_bytes(node, dag, ptune));
        int num_in_bufs = 0;
        for (const auto &arg : dag.inferred_args) {
            if (arg.is_input() && arg.is_buffer()) {
                ++num_in_bufs;
            }
        }
        if (num_in_bufs >= 2) {
            ext_bytes *= compute_contraction_reload_mult();
        }
        func_dram_bytes += ext_bytes;
    } else if (any_root_leaf) {
        // Include raw `ImageParam` operand buffers (e.g. convolution weight tensors) read by this
        // kernel's stages alongside cross-subgraph `ComputeRoot` activations so multi-subgraph
        // contractions account for weight streaming traffic as well as activation traffic.
        std::unordered_set<int> counted_wrappers;
        for (int s_idx : kernel_nodes) {
            const FuncNode &snode = dag.nodes[s_idx];
            if (snode.is_wrapper && snode.producers.empty()) {
                if (counted_wrappers.insert(s_idx).second) {
                    const double wb = static_cast<double>(estimated_root_bytes_u64(snode));
                    func_dram_bytes += wb;
                    root_leaf_bytes += wb;
                }
                continue;
            }
            for (const std::string &pname : snode.producers) {
                const FuncNode *pnode = dag.find_node(pname);
                if (pnode && pnode->is_wrapper && pnode->producers.empty() &&
                    counted_wrappers.insert(pnode->topo_index).second) {
                    const double wb = static_cast<double>(estimated_root_bytes_u64(*pnode));
                    func_dram_bytes += wb;
                    root_leaf_bytes += wb;
                }
            }
        }
        if (root_leaf_bytes > 0.0) {
            const double reload_mult = compute_contraction_reload_mult();
            if (reload_mult > 1.0) {
                func_dram_bytes += root_leaf_bytes * (reload_mult - 1.0);
            }
        }
    }
    return func_dram_bytes;
}

// Estimates parallel wave tail-imbalance and thread-pool barrier / GPU kernel launch overhead
// (in ns) for `ComputeRoot` stage `node`. Pure function.
double estimate_root_imbalance_and_launch_ns(const FuncNode &node,
                                             const FuncScheduleSpec &spec,
                                             const PerFuncFootprint &fp,
                                             double ideal_func_ns,
                                             uint64_t target_parallel_units,
                                             bool is_gpu,
                                             const HardwareProfile &hw,
                                             const CostModelParams &costs,
                                             const PrunerConfig &ptune) {
    const uint64_t trips = estimate_parallel_trips(node, spec, fp.tile_x, fp.tile_y, is_gpu);
    const bool tiny_serial_table =
        (!is_gpu && trips <= 1 &&
         estimated_root_points_u64(node) < ptune.tiny_serial_table_max_points);

    double wave_imbalance_ns = 0.0;
    if (!tiny_serial_table) {
        const uint64_t waves = ceil_div_u64(trips, target_parallel_units);
        const double utilization =
            static_cast<double>(trips) /
            static_cast<double>((std::max)(uint64_t{1}, saturating_mul_u64(waves, target_parallel_units)));
        wave_imbalance_ns = ideal_func_ns * ((1.0 / (std::max)(1e-4, utilization)) - 1.0);
    }

    // `is_gpu` also covers GPU-bound candidates on a non-GPU model, whose `costs` hold the CPU
    // barrier, so the GPU launch cost is read from the profile directly.
    const double launch_overhead_ns =
        is_gpu ? (hw.memory_system.gpu_launch_ns > 0.0 ? hw.memory_system.gpu_launch_ns : ptune.gpu_kernel_launch_ns) :
                 (trips > 1 ? (costs.launch_or_barrier_ns +
                               costs.per_task_dispatch_ns *
                                   (std::min)(static_cast<double>(trips), ptune.max_dispatched_tasks)) :
                              0.0);
    const double alloc_overhead_ns =
        !node.is_output ?
            (static_cast<double>((std::max)(int64_t{0}, node.estimated_root_bytes)) *
             costs.alloc_ns_per_byte) :
            0.0;
    return wave_imbalance_ns + launch_overhead_ns + alloc_overhead_ns;
}

}  // namespace

double evaluate_roofline_work_ns(const CostModelParams &costs,
                                 int64_t alu_ops,
                                 int64_t dram_bytes,
                                 double sync_ns) {
    return evaluate_roofline_work_f64_ns(
        costs,
        static_cast<double>((std::max)(int64_t{0}, alu_ops)),
        static_cast<double>((std::max)(int64_t{0}, dram_bytes)),
        sync_ns);
}

void evaluate_roofline_lower_bound(ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
                                   const TraceReport &trace,
                                   const Subgraph &sg,
                                   const SubgraphFootprintPlan &plan,
                                   const HardwareProfile &hw,
                                   bool is_gpu,
                                   double *roofline_ns_out,
                                   const CostModelParams &costs,
                                   const PrunerConfig &ptune) {
    const double peak_flops_per_ns =
        (std::max)(1e-3, hw.memory_system.peak_fp32_gflops > 0.0 ?
                             hw.memory_system.peak_fp32_gflops :
                             costs.sustained_alu_ops_per_ns);
    const double dram_bytes_per_ns =
        (std::max)(1e-3, hw.memory_system.sustained_dram_bw_gbps > 0.0 ?
                             hw.memory_system.sustained_dram_bw_gbps :
                             costs.dram_bw_bytes_per_ns);
    const std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    const uint64_t target_parallel_units =
        is_gpu ? static_cast<uint64_t>((std::max)(1, hw.gpu.compute_units)) :
                 static_cast<uint64_t>((std::max)(1, hw.core_topology.effective_threads()));

    std::map<int, double> inlined_ns_into_host;
    const double total_inline_ns = accumulate_inlined_host_ns(
        candidate, dag, trace, sg, plan, hw, is_gpu, costs, &inlined_ns_into_host);
    double total_effective_flops = 0.0;
    double total_dram_bytes = 0.0;
    double total_imbalance_and_launch_ns = 0.0;

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement == PlacementKind::ComputeInline) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);

        const double base_ops = static_cast<double>(total_func_ops(node, /*count_loads=*/false));
        const FuncScheduleSpec *exec_spec = spec;
        if (is_gpu && spec->placement == PlacementKind::ComputeAt &&
            spec->memory_type == MemoryType::Register &&
            fp.root_host_idx >= 0 && static_cast<size_t>(fp.root_host_idx) < dag.nodes.size()) {
            if (const FuncScheduleSpec *hs = find_spec(candidate, dag.nodes[fp.root_host_idx])) {
                exec_spec = hs;
            }
        }
        const bool is_fused_tile_mma =
            std::any_of(spec->stagings.begin(), spec->stagings.end(), [](const StagingSpec &vn) {
                return vn.kind == StagingKind::SelfWrapRoot && vn.memory_type == MemoryType::Tile &&
                       !vn.anchor_func.empty() && !vn.compute_at_var.empty();
            });
        const bool is_tile_mma = (spec->memory_type == MemoryType::Tile) || is_fused_tile_mma;
        const bool is_sme_streaming =
            !is_gpu && std::any_of(spec->stages.begin(), spec->stages.end(),
                                   [](const StageScheduleSpec &st) {
                                       return !st.sme_streaming_var().empty();
                                   });
        const double vec_penalty =
            is_tile_mma ?
                (1.0 / (std::max)(1.0, is_gpu ? ptune.metal_simdgroup_matrix_peak_mult :
                                                ptune.amx_peak_mult)) :
                compute_stage0_simd_penalty(
                    node, *exec_spec, trace, hw, is_gpu, /*include_scatter_and_stride=*/true, costs) /
                    (is_sme_streaming ? (std::max)(0.1, ptune.sme_streaming_peak_mult) : 1.0);
        const double own_flops = base_ops * fp.recompute_rho * vec_penalty;
        // Funcs inlined into this one run inside its loops, on the compute side of its Roofline.
        const double compute_ns = own_flops / peak_flops_per_ns + inlined_ns_into_host[f_idx];

        const bool is_real_root = (spec->placement == PlacementKind::ComputeRoot) && !is_fused_tile_mma;
        const double func_dram_bytes =
            is_real_root ?
                estimate_root_func_dram_bytes(f_idx, node, fp, candidate, dag, sg_set, hw, is_gpu, ptune) :
                0.0;
        const double ideal_func_ns = (std::max)(compute_ns, func_dram_bytes / dram_bytes_per_ns);
        const double func_imbalance_ns =
            is_real_root ?
                estimate_root_imbalance_and_launch_ns(
                    node, *spec, fp, ideal_func_ns, target_parallel_units, is_gpu, hw, costs, ptune) :
                0.0;

        spec->est_roofline_ns = ideal_func_ns + func_imbalance_ns;
        total_effective_flops += own_flops;
        total_dram_bytes += func_dram_bytes;
        total_imbalance_and_launch_ns += func_imbalance_ns;
    }

    *roofline_ns_out =
        (std::max)(total_effective_flops / peak_flops_per_ns + total_inline_ns,
                   total_dram_bytes / dram_bytes_per_ns) +
        total_imbalance_and_launch_ns;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
