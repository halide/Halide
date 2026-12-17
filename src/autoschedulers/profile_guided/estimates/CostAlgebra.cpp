// Single-source physical work, memory-tier traffic, and Roofline latency breakdown (`StageCostTerms`).

#include "estimates/CostAlgebra.h"

#include "analysis/Dataflow.h"
#include "analysis/ProxyTrace.h"
#include "estimates/Footprint.h"
#include "schedule/Schedule.h"
#include "schedule/Simulation.h"
#include "util/FuncBitSet.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <unordered_set>
#include <utility>
#include <vector>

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

uint64_t stage_points_u64(const FuncNode &node, const StageAnalysis &st) {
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
    return saturating_mul_u64(pure_pts, rdom_pts);
}

// Sums ALU operations, plus loads when `count_loads`, over every point of each stage's iteration
// domain (pure dims times RDom) of `node`. Pure function.
uint64_t total_func_ops(const FuncNode &node, bool count_loads) {
    if (node.stages.empty()) {
        return estimated_root_points_u64(node);
    }
    uint64_t total = 0;
    for (const auto &st : node.stages) {
        const uint64_t stage_pts = stage_points_u64(node, st);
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
                                     const FuncBitSet &sg_mask,
                                     const std::vector<int> &sg_indices,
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
        const FuncNode *pnode = dag.node_at(p_idx);
        if (pnode == nullptr) {
            continue;
        }
        const FuncScheduleSpec *pspec = candidate.spec_for(*pnode);
        const bool p_is_root =
            !sg_mask.test(p_idx) || !pspec || pspec->placement == PlacementKind::ComputeRoot;
        if (!p_is_root) {
            continue;
        }
        any_root_leaf = true;
        const EdgeSpanInfo edge = summarize_edge(*pnode, node);
        const uint64_t h_p = dim_extent_u64(*pnode, 1);
        const double strip_halo_factor =
            (fp.tile_y < h_p && edge.span_y > 1) ?
                static_cast<double>(fp.tile_y + edge.span_y - 1) / static_cast<double>(fp.tile_y) :
                1.0;
        const double leaf_b =
            static_cast<double>(estimated_root_bytes_u64(*pnode)) * (std::min)(2.0, strip_halo_factor);
        func_dram_bytes += leaf_b;
        root_leaf_bytes += leaf_b;
    }

    // Collect every subgraph node fused into `f_idx`'s kernel (both `ComputeInline` and
    // `ComputeAt`/`StoreAtComputeAt` stages), plus any cross-subgraph `ComputeRoot` inputs they read.
    FuncBitSet kernel_nodes(dag.nodes.size());
    FuncBitSet kernel_root_leaves(dag.nodes.size());
    detail::SmallFuncIdStack work;
    for (int v_idx : visited) {
        kernel_nodes.set(v_idx);
        work.push_back(static_cast<FuncId>(v_idx));
    }
    for (const auto &[p_idx, box] : leaf_boxes) {
        (void)box;
        const FuncNode *pnode = dag.node_at(p_idx);
        if (pnode == nullptr) {
            continue;
        }
        const FuncScheduleSpec *pspec = candidate.spec_for(*pnode);
        const bool p_is_root =
            !sg_mask.test(p_idx) || !pspec || pspec->placement == PlacementKind::ComputeRoot;
        if (p_is_root) {
            kernel_root_leaves.set(p_idx);
        } else if (!kernel_nodes.test(p_idx)) {
            kernel_nodes.set(p_idx);
            work.push_back(static_cast<FuncId>(p_idx));
        }
    }
    while (!work.empty()) {
        const FuncId cur = work.pop_back();
        const FuncNode *cur_node = dag.node_at(cur);
        if (cur_node == nullptr) {
            continue;
        }
        detail::for_each_direct_producer_id(dag, *cur_node, [&](FuncId p_idx) {
            const FuncNode *pnode = dag.node_at(p_idx);
            if (pnode == nullptr) {
                return;
            }
            const FuncScheduleSpec *pspec = candidate.spec_for(*pnode);
            const bool p_is_root =
                !sg_mask.test(p_idx) || !pspec || pspec->placement == PlacementKind::ComputeRoot;
            if (p_is_root) {
                if (!kernel_root_leaves.test(p_idx)) {
                    kernel_root_leaves.set(p_idx);
                    if (!leaf_boxes.count(p_idx)) {
                        const double leaf_b = static_cast<double>(estimated_root_bytes_u64(*pnode));
                        func_dram_bytes += leaf_b;
                        root_leaf_bytes += leaf_b;
                        any_root_leaf = true;
                    }
                }
            } else if (!kernel_nodes.test(p_idx)) {
                kernel_nodes.set(p_idx);
                work.push_back(p_idx);
            }
        });
    }

    auto compute_contraction_reload_mult = [&]() -> double {
        // Contraction panel reload accounting: on outer-product contractions (`has_rvar_bound_producer`),
        // each threadblock / L2 tile re-streams operand panels across orthogonal output tiles;
        // cooperative `.in()` staging (`WrapEdge`) and 2D `(cx * cy)` register tiles divide reloads.
        bool has_rvar_operand = false;
        if (node.root_bounds.size() >= 2) {
            for (int s_idx : sg_indices) {
                if (any_root_leaf && !kernel_nodes.test(s_idx)) {
                    continue;
                }
                const FuncNode *snode = dag.node_at(s_idx);
                if (snode == nullptr) {
                    continue;
                }
                for (const StageAnalysis &sa : snode->stages) {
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
            const FuncNode *snode = dag.node_at(idx);
            const FuncScheduleSpec *ss = snode ? candidate.spec_for(*snode) : nullptr;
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
                        const FuncId cid = dag.find_node_index(cn);
                        if (cid != kInvalidFuncId && sg_mask.test(cid)) {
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
        for (int s_idx : sg_indices) {
            count_stagings(s_idx, /*require_sg_consumer=*/false);
        }
        kernel_root_leaves.for_each([&](FuncId p_idx) {
            if (!sg_mask.test(p_idx)) {
                count_stagings(p_idx, /*require_sg_consumer=*/true);
            }
        });
        const FuncScheduleSpec *root_spec = candidate.spec_for(node);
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
        FuncBitSet counted_wrappers(dag.nodes.size());
        kernel_nodes.for_each([&](FuncId s_idx) {
            const FuncNode *snode = dag.node_at(s_idx);
            if (snode == nullptr) {
                return;
            }
            if (snode->is_wrapper && snode->producer_indices.empty() && snode->producers.empty()) {
                if (!counted_wrappers.test(s_idx)) {
                    counted_wrappers.set(s_idx);
                    const double wb = static_cast<double>(estimated_root_bytes_u64(*snode));
                    func_dram_bytes += wb;
                    root_leaf_bytes += wb;
                }
                return;
            }
            detail::for_each_direct_producer_id(dag, *snode, [&](FuncId pid) {
                const FuncNode *pnode = dag.node_at(pid);
                if (pnode && pnode->is_wrapper && pnode->producer_indices.empty() &&
                    pnode->producers.empty() && !counted_wrappers.test(pid)) {
                    counted_wrappers.set(pid);
                    const double wb = static_cast<double>(estimated_root_bytes_u64(*pnode));
                    func_dram_bytes += wb;
                    root_leaf_bytes += wb;
                }
            });
        });
        if (root_leaf_bytes > 0.0) {
            const double reload_mult = compute_contraction_reload_mult();
            if (reload_mult > 1.0) {
                func_dram_bytes += root_leaf_bytes * (reload_mult - 1.0);
            }
        }
    }
    return func_dram_bytes;
}

// Estimates parallel wave tail-imbalance, thread-pool barrier / GPU kernel launch overhead,
// and root intermediate allocation overhead (in ns) for `ComputeRoot` stage `node`.
double estimate_root_imbalance_and_launch_ns(const FuncNode &node,
                                             const FuncScheduleSpec &spec,
                                             const PerFuncFootprint &fp,
                                             double ideal_func_ns,
                                             uint64_t target_parallel_units,
                                             bool is_gpu,
                                             const HardwareProfile &hw,
                                             const CostModelParams &costs,
                                             const PrunerConfig &ptune,
                                             double *launch_and_imbalance_out,
                                             double *alloc_out,
                                             uint64_t *trips_out) {
    const uint64_t trips = estimate_parallel_trips(node, spec, fp.tile_x, fp.tile_y, is_gpu);
    *trips_out = trips;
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
        is_gpu ? (hw.memory_system.gpu_launch_ns > 0.0 ?
                      hw.memory_system.gpu_launch_ns :
                      ptune.gpu_kernel_launch_ns) :
                 (trips > 1 ? (costs.launch_or_barrier_ns +
                               costs.per_task_dispatch_ns *
                                   (std::min)(static_cast<double>(trips), ptune.max_dispatched_tasks)) :
                              0.0);
    const double alloc_overhead_ns =
        !node.is_output ?
            (static_cast<double>((std::max)(int64_t{0}, node.estimated_root_bytes)) *
             costs.alloc_ns_per_byte) :
            0.0;
    *launch_and_imbalance_out = wave_imbalance_ns + launch_overhead_ns;
    *alloc_out = alloc_overhead_ns;
    return (*launch_and_imbalance_out) + alloc_overhead_ns;
}

double estimate_func_local_rw_bytes(const FuncNode &node,
                                    const FuncScheduleSpec &spec,
                                    double recompute_rho) {
    const double bpp = static_cast<double>(bytes_per_point_u64(node));
    const double rho = (std::max)(1.0, recompute_rho);
    if (node.stages.empty()) {
        const double stores = (spec.placement == PlacementKind::ComputeInline) ? 0.0 : 1.0;
        const double loads = (node.producer_indices.empty() && node.producers.empty()) ? 0.0 : 1.0;
        return static_cast<double>(estimated_root_points_u64(node)) * rho * (loads + stores) * bpp;
    }
    double total = 0.0;
    for (const StageAnalysis &st : node.stages) {
        const double pts = static_cast<double>(stage_points_u64(node, st)) * rho;
        const int64_t stores = (spec.placement == PlacementKind::ComputeInline) ? 0 : st.ops.stores;
        const int64_t rw = (std::max)(int64_t{0}, st.ops.loads + stores);
        total += pts * static_cast<double>(rw) * bpp;
    }
    return total;
}

double estimate_scalar_and_gather_ops(const FuncNode &node,
                                      const FuncScheduleSpec &spec,
                                      const FuncScheduleSpec &exec_spec,
                                      bool is_gpu,
                                      double recompute_rho,
                                      const CostModelParams &costs) {
    const double rho = (std::max)(1.0, recompute_rho);
    double scalar_ops = 0.0;
    double gather_scatter_ops = 0.0;
    for (size_t s = 0; s < node.stages.size(); ++s) {
        const StageAnalysis &st = node.stages[s];
        const double evals = static_cast<double>(stage_points_u64(node, st)) * rho;
        if (!stage_is_vectorized_or_threaded(exec_spec, s, is_gpu)) {
            const int64_t stores =
                (spec.placement == PlacementKind::ComputeInline) ? 0 : st.ops.stores;
            scalar_ops += evals * static_cast<double>((std::max)(int64_t{0}, st.ops.loads + stores));
        }
        for (const EdgeFootprint &ef : node.incoming_edges) {
            if (ef.consumer_stage == st.stage_index && ef.has_data_dependent_gather) {
                gather_scatter_ops += evals * static_cast<double>((std::max)(1, ef.call_site_count));
            }
        }
        const StageScheduleSpec *sst = find_stage_spec(spec, st.stage_index);
        if (st.has_scatter_store && !(sst != nullptr && sst->rfactor.enabled)) {
            gather_scatter_ops += evals * static_cast<double>((std::max)(int64_t{1}, st.ops.stores));
        }
    }
    return scalar_ops + (std::max)(1.0, costs.gather_cache_miss_multiplier) * gather_scatter_ops;
}

void accumulate_staging_traffic(const FuncScheduleSpec &spec, StageCostTerms &terms) {
    for (const StagingSpec &vn : spec.stagings) {
        if (vn.est_bytes == 0 ||
            vn.memory_type == MemoryType::Register ||
            vn.memory_type == MemoryType::Tile) {
            continue;
        }
        if (vn.memory_type == MemoryType::GPUShared ||
            vn.memory_type == MemoryType::GPUSharedAsync ||
            vn.memory_type == MemoryType::Stack) {
            terms.l1_or_shared_bytes += static_cast<double>(vn.est_bytes);
        } else {
            terms.l2_bytes += static_cast<double>(vn.est_bytes);
        }
    }
}

SubgraphCostBreakdown evaluate_subgraph_cost_breakdown_impl(
    const ScheduleTree &candidate,
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    const Subgraph &sg,
    const SubgraphFootprintPlan &plan,
    const HardwareModel &hw_model,
    const PrunerConfig &ptune,
    std::vector<double> *func_roofline_annotations) {
    SubgraphCostBreakdown out;
    out.per_func.resize(sg.func_indices.size());
    if (func_roofline_annotations != nullptr) {
        func_roofline_annotations->assign(sg.func_indices.size(), -1.0);
    }
    if (sg.func_indices.empty()) {
        return out;
    }

    const HardwareProfile &hw = hw_model.raw_profile;
    const CostModelParams &costs = hw_model.costs;
    const bool is_gpu = candidate_uses_gpu(candidate, sg, dag, hw_model);
    const double peak_flops_per_ns = (std::max)(1e-3, costs.peak_compute_ops_per_ns);
    const double dram_bytes_per_ns = (std::max)(1e-3, costs.structural_dram_bw_bytes_per_ns);
    const FuncBitSet sg_mask = sg.member_mask();
    const uint64_t target_parallel_units =
        is_gpu ? static_cast<uint64_t>((std::max)(1, hw.gpu.compute_units)) :
                 static_cast<uint64_t>((std::max)(1, hw.core_topology.effective_threads()));

    const MemoryTierSpec *l1_tier =
        hw_model.memory.find_tier(is_gpu ? MemoryTierId::GPUShared : MemoryTierId::L1D);
    const uint64_t l1_cap =
        (l1_tier != nullptr && l1_tier->capacity_bytes > 0) ?
            l1_tier->capacity_bytes :
            (is_gpu ? ptune.default_gpu_shared_bytes : ptune.default_l1d_bytes);
    const MemoryTierSpec *l2_tier = hw_model.memory.find_tier(MemoryTierId::L2);
    const uint64_t l2_cap =
        (l2_tier != nullptr && l2_tier->capacity_bytes > 0) ?
            l2_tier->capacity_bytes :
            ptune.default_l2_bytes;

    // Pass 1: ComputeInline stages — re-evaluated `recompute_rho` times per consumer point,
    // charging ALU ops + loads at the calibrated stencil rate (`sustained_alu_ops_per_ns`).
    std::map<int, double> inlined_ns_into_host;
    double total_inline_ns = 0.0;
    for (size_t pos = 0; pos < sg.func_indices.size(); ++pos) {
        const int f_idx = sg.func_indices[pos];
        const FuncNode *node_ptr = dag.node_at(f_idx);
        if (node_ptr == nullptr) {
            continue;
        }
        const FuncNode &node = *node_ptr;
        const FuncScheduleSpec *spec = candidate.spec_for(node);
        if (!spec || spec->placement != PlacementKind::ComputeInline) {
            continue;
        }
        if (func_roofline_annotations != nullptr) {
            (*func_roofline_annotations)[pos] = 0.0;
        }
        const auto fp_it = plan.by_func.find(f_idx);
        const PerFuncFootprint fp = (fp_it != plan.by_func.end()) ? fp_it->second : PerFuncFootprint{};
        const FuncScheduleSpec *exec_spec = spec;
        if (const FuncNode *hnode = dag.node_at(fp.root_host_idx)) {
            if (const FuncScheduleSpec *hs = candidate.spec_for(*hnode)) {
                exec_spec = hs;
            }
        }
        const double work_ops = static_cast<double>(total_func_ops(node, /*count_loads=*/true));
        const double vec_penalty = compute_stage0_simd_penalty(
            node, *exec_spec, trace, hw, is_gpu, /*include_scatter_and_stride=*/false, costs);
        const double scaled_ops = work_ops * fp.recompute_rho * vec_penalty;
        const double inline_ns = evaluate_roofline_work_f64_ns(costs, scaled_ops, 0.0);

        StageCostTerms &terms = out.per_func[pos];
        terms.effective_alu_ops = (std::max)(0.0, scaled_ops);
        accumulate_staging_traffic(*spec, terms);
        terms.scalar_and_gather_ops =
            estimate_scalar_and_gather_ops(node, *spec, *exec_spec, is_gpu, fp.recompute_rho, costs);
        terms.inlined_recompute_ns = inline_ns;

        inlined_ns_into_host[fp.root_host_idx] += inline_ns;
        total_inline_ns += inline_ns;
    }

    // Pass 2: Realized stages (`ComputeRoot`, `ComputeAt`, `StoreAtComputeAt`).
    double total_effective_flops = 0.0;
    double total_dram_bytes = 0.0;
    double total_imbalance_and_launch_ns = 0.0;

    for (size_t pos = 0; pos < sg.func_indices.size(); ++pos) {
        const int f_idx = sg.func_indices[pos];
        const FuncNode *node_ptr = dag.node_at(f_idx);
        if (node_ptr == nullptr) {
            continue;
        }
        const FuncNode &node = *node_ptr;
        const FuncScheduleSpec *spec = candidate.spec_for(node);
        if (!spec || spec->placement == PlacementKind::ComputeInline) {
            continue;
        }
        const auto fp_it = plan.by_func.find(f_idx);
        const PerFuncFootprint fp = (fp_it != plan.by_func.end()) ? fp_it->second : PerFuncFootprint{};

        const double base_ops = static_cast<double>(total_func_ops(node, /*count_loads=*/false));
        const FuncScheduleSpec *exec_spec = spec;
        if (is_gpu && spec->placement == PlacementKind::ComputeAt &&
            spec->memory_type == MemoryType::Register) {
            if (const FuncNode *hnode = dag.node_at(fp.root_host_idx)) {
                if (const FuncScheduleSpec *hs = candidate.spec_for(*hnode)) {
                    exec_spec = hs;
                }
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
        const double own_compute_ns = own_flops / peak_flops_per_ns;
        const double compute_ns = own_compute_ns + inlined_ns_into_host[f_idx];

        const bool is_real_root = (spec->placement == PlacementKind::ComputeRoot) && !is_fused_tile_mma;
        const double func_dram_bytes =
            is_real_root ?
                estimate_root_func_dram_bytes(
                    f_idx, node, fp, candidate, dag, sg_mask, sg.func_indices, hw, is_gpu, ptune) :
                0.0;
        const double ideal_func_ns = (std::max)(compute_ns, func_dram_bytes / dram_bytes_per_ns);

        double launch_and_imbalance_ns = 0.0;
        double alloc_ns = 0.0;
        uint64_t root_trips = 1ULL;
        const double func_imbalance_ns =
            is_real_root ?
                estimate_root_imbalance_and_launch_ns(
                    node, *spec, fp, ideal_func_ns, target_parallel_units, is_gpu, hw, costs, ptune,
                    &launch_and_imbalance_ns, &alloc_ns, &root_trips) :
                0.0;

        if (func_roofline_annotations != nullptr) {
            (*func_roofline_annotations)[pos] = ideal_func_ns + func_imbalance_ns;
        }

        StageCostTerms &terms = out.per_func[pos];
        terms.effective_alu_ops = (std::max)(0.0, own_flops);
        accumulate_staging_traffic(*spec, terms);

        const double local_rw_bytes = estimate_func_local_rw_bytes(node, *spec, fp.recompute_rho);
        if (is_real_root) {
            terms.dram_bytes = (std::max)(0.0, func_dram_bytes);
            const uint64_t root_b = estimated_root_bytes_u64(node);
            if (root_b <= l1_cap) {
                terms.l1_or_shared_bytes += (std::max)(0.0, local_rw_bytes - func_dram_bytes);
            } else if (root_b <= l2_cap) {
                terms.l2_bytes += (std::max)(0.0, local_rw_bytes - func_dram_bytes);
            }
            if (is_gpu) {
                terms.sync_and_alloc_events = 1.0;
            } else {
                const double barrier_events =
                    (root_trips > 1) ?
                        (costs.launch_or_barrier_ns / (std::max)(1.0, costs.per_task_dispatch_ns)) +
                            (std::min)(static_cast<double>(root_trips), ptune.max_dispatched_tasks) :
                        0.0;
                terms.sync_and_alloc_events = barrier_events + (!node.is_output ? 1.0 : 0.0);
            }
        } else {
            const double traffic = (std::max)(static_cast<double>(fp.alloc_bytes), local_rw_bytes);
            if (spec->memory_type == MemoryType::Register || spec->memory_type == MemoryType::Tile) {
                // Register/matrix-tile accumulators incur zero cache/shared traffic beyond stagings.
            } else if (is_gpu) {
                if (spec->memory_type == MemoryType::GPUShared ||
                    spec->memory_type == MemoryType::GPUSharedAsync) {
                    terms.l1_or_shared_bytes += traffic;
                    terms.sync_and_alloc_events += 0.05;
                } else {
                    terms.l2_bytes += traffic;
                }
            } else {
                if (spec->memory_type == MemoryType::Stack || fp.alloc_bytes <= l1_cap) {
                    terms.l1_or_shared_bytes += traffic;
                } else if (spec->placement == PlacementKind::StoreAtComputeAt && fp.alloc_bytes > 0) {
                    const double l1_frac = std::clamp(
                        static_cast<double>(fp.active_l1_bytes) / static_cast<double>(fp.alloc_bytes),
                        0.25, 1.0);
                    terms.l1_or_shared_bytes += l1_frac * traffic;
                    terms.l2_bytes += (1.0 - l1_frac) * traffic;
                } else {
                    terms.l2_bytes += traffic;
                }
                if (spec->memory_type != MemoryType::Stack) {
                    uint64_t host_trips = 1ULL;
                    if (const FuncNode *hn = dag.node_at(fp.root_host_idx)) {
                        if (const FuncScheduleSpec *hs = candidate.spec_for(*hn)) {
                            const auto hfp = plan.by_func.find(fp.root_host_idx);
                            const uint64_t htx = (hfp != plan.by_func.end()) ? hfp->second.tile_x : 1ULL;
                            const uint64_t hty = (hfp != plan.by_func.end()) ? hfp->second.tile_y : 1ULL;
                            host_trips = estimate_parallel_trips(*hn, *hs, htx, hty, /*is_gpu=*/false);
                        }
                    }
                    const double eff_thr =
                        static_cast<double>((std::max)(1, hw.core_topology.effective_threads()));
                    terms.sync_and_alloc_events +=
                        spec->hoist_storage ? eff_thr : static_cast<double>(host_trips);
                }
            }
        }

        terms.scalar_and_gather_ops =
            estimate_scalar_and_gather_ops(node, *spec, *exec_spec, is_gpu, fp.recompute_rho, costs);
        terms.peak_compute_ns = own_compute_ns;
        terms.dram_transfer_ns = func_dram_bytes / dram_bytes_per_ns;
        terms.alloc_ns = alloc_ns;
        terms.launch_and_imbalance_ns = launch_and_imbalance_ns;

        total_effective_flops += own_flops;
        total_dram_bytes += func_dram_bytes;
        total_imbalance_and_launch_ns += func_imbalance_ns;
    }

    for (const StageCostTerms &terms : out.per_func) {
        out.total += terms;
    }
    out.total.peak_compute_ns = total_effective_flops / peak_flops_per_ns;
    out.total.inlined_recompute_ns = total_inline_ns;
    out.total.dram_transfer_ns = total_dram_bytes / dram_bytes_per_ns;
    out.roofline_ns =
        (std::max)(out.total.peak_compute_ns + total_inline_ns, out.total.dram_transfer_ns) +
        total_imbalance_and_launch_ns;
    return out;
}

}  // namespace

SubgraphCostBreakdown evaluate_subgraph_cost_breakdown(
    ScheduleTree &candidate,
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    const Subgraph &sg,
    const SubgraphFootprintPlan &plan,
    const HardwareModel &hw_model,
    const PrunerConfig &ptune,
    bool annotate_candidate) {
    std::vector<double> annotations;
    SubgraphCostBreakdown out = evaluate_subgraph_cost_breakdown_impl(
        candidate, dag, trace, sg, plan, hw_model, ptune,
        annotate_candidate ? &annotations : nullptr);
    if (annotate_candidate) {
        for (size_t pos = 0; pos < sg.func_indices.size(); ++pos) {
            if (annotations[pos] < 0.0) {
                continue;
            }
            if (const FuncNode *node = dag.node_at(sg.func_indices[pos])) {
                if (FuncScheduleSpec *spec = candidate.spec_for(*node)) {
                    spec->est_roofline_ns = annotations[pos];
                }
            }
        }
    }
    return out;
}

SubgraphCostBreakdown evaluate_subgraph_cost_breakdown_readonly(
    const ScheduleTree &candidate,
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    const Subgraph &sg,
    const SubgraphFootprintPlan &plan,
    const HardwareModel &hw_model,
    const PrunerConfig &ptune) {
    return evaluate_subgraph_cost_breakdown_impl(
        candidate, dag, trace, sg, plan, hw_model, ptune, nullptr);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
