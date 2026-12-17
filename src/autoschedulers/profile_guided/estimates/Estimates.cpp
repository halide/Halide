#include "estimates/Estimates.h"

#include "analysis/Dataflow.h"
#include "estimates/CostAlgebra.h"
#include "estimates/Footprint.h"
#include "schedule/Simulation.h"
#include "util/Format.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <numeric>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Estimates total GPU threads per threadgroup across all thread/lane bindings of stage 0.
int estimate_cta_threads(const FuncNode &node,
                         const FuncScheduleSpec &spec,
                         const PerFuncFootprint &fp) {
    const StageScheduleSpec *st0 = find_stage_spec(spec, 0);
    if (st0 == nullptr) {
        return 1;
    }
    const auto extents = compute_stage_var_extents(node, spec, 0);
    uint64_t threads = 1;
    bool any = false;
    for (const LoopBinding &lb : st0->bindings) {
        if (lb.annotation != LoopAnnotation::GPUThread &&
            lb.annotation != LoopAnnotation::GPULane) {
            continue;
        }
        any = true;
        uint64_t ext = 1;
        if (const auto it = extents.find(lb.var); it != extents.end()) {
            ext = it->second;
        } else if (lb.var.find('x') != std::string::npos) {
            ext = fp.tile_x;
        } else if (lb.var.find('y') != std::string::npos) {
            ext = fp.tile_y;
        }
        threads = saturating_mul_u64(threads, (std::max)(uint64_t{1}, ext));
    }
    return any ? static_cast<int>((std::min)(threads, uint64_t{4096})) : 1;
}

// Estimates live vector/scalar registers per thread from stage SSA count, tuple width, and unroll.
int estimate_live_registers(const FuncNode &node, const FuncScheduleSpec &spec) {
    int base_ssa = (std::max)(1, node.num_tuple_elements) + 2;
    if (const StageAnalysis *sa0 = find_stage_analysis(node, 0); sa0 != nullptr && sa0->live_ssa_values > 0) {
        base_ssa = sa0->live_ssa_values;
    }
    int unroll_prod = (std::max)(1, spec.unroll_factor);
    if (const StageScheduleSpec *st0 = find_stage_spec(spec, 0)) {
        const auto extents = compute_stage_var_extents(node, spec, 0);
        int b_unroll = 1;
        for (const LoopBinding &lb : st0->bindings) {
            if (lb.annotation != LoopAnnotation::Unroll || lb.is_rvar) {
                continue;
            }
            if (const auto it = extents.find(lb.var); it != extents.end()) {
                b_unroll = (std::min)(256, b_unroll * static_cast<int>((std::max)(uint64_t{1}, it->second)));
            }
        }
        unroll_prod = (std::max)(unroll_prod, b_unroll);
    }
    return base_ssa * unroll_prod;
}

// Computes GPU SM active-thread occupancy and concurrent blocks/SM via `ExecutionHierarchy`.
void estimate_occupancy(const FuncNode &node,
                        const FuncScheduleSpec &spec,
                        const PerFuncFootprint &fp,
                        uint64_t kernel_shared_bytes,
                        const HardwareModel &hw_model,
                        FuncEstimate &out) {
    const HardwareProfile &hw = hw_model.raw_profile;
    out.est_live_regs = estimate_live_registers(node, spec);
    if (!hw_model.caps.is_gpu) {
        const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
        out.cta_threads = 1;
        out.blocks_per_sm = 1;
        out.occupancy = (std::min)(1.0, static_cast<double>(out.parallel_trips) /
                                            static_cast<double>(eff_threads));
        return;
    }

    const MemoryTierSpec *sh_tier = hw_model.memory.find_tier(MemoryTierId::GPUShared);
    const uint64_t smem_cap =
        (sh_tier != nullptr && sh_tier->capacity_bytes > 0) ?
            sh_tier->capacity_bytes :
            (std::max)(uint64_t{1}, hw.gpu.threadgroup_memory_bytes);
    const int max_thr_sm = (std::max)(1, hw_model.hierarchy.max_lanes_per_unit);
    const int max_reg_lane = (std::max)(1, hw.gpu.max_registers_per_thread > 0 ?
                                               hw.gpu.max_registers_per_thread :
                                               hw_model.hierarchy.registers_per_lane);
    const int reg_cap_thread =
        (spec.max_registers() > 0) ? (std::min)(spec.max_registers(), max_reg_lane) : max_reg_lane;
    const int regs_per_thread = (std::min)(reg_cap_thread, (std::max)(1, out.est_live_regs));

    out.cta_threads = estimate_cta_threads(node, spec, fp);
    out.cta_shared_bytes = kernel_shared_bytes;
    out.blocks_per_sm = hw_model.hierarchy.estimate_active_workgroups_per_unit(
        out.cta_threads, kernel_shared_bytes, regs_per_thread, smem_cap);
    const int active_threads = (std::min)(max_thr_sm, out.blocks_per_sm * out.cta_threads);
    out.occupancy = static_cast<double>(active_threads) / static_cast<double>(max_thr_sm);
}

// Computes wave, spatial-tile, work/halo, and memory-coalescing efficiency factors in (0, 1].
void estimate_efficiency(const FuncNode &node,
                         const FuncScheduleSpec &spec,
                         const PerFuncFootprint &fp,
                         const HardwareModel &hw_model,
                         FuncEstimate &out) {
    const HardwareProfile &hw = hw_model.raw_profile;
    // 1. Wave / parallel efficiency against true concurrent dispatch capacity.
    const uint64_t par_units =
        hw_model.caps.is_gpu ?
            static_cast<uint64_t>((std::max)(1, hw.gpu.compute_units) * (std::max)(1, out.blocks_per_sm)) :
            static_cast<uint64_t>((std::max)(1, hw.core_topology.effective_threads()));
    if (spec.placement == PlacementKind::ComputeRoot && out.parallel_trips > 1) {
        const uint64_t waves = ceil_div_u64(out.parallel_trips, par_units);
        out.parallel_efficiency =
            static_cast<double>(out.parallel_trips) /
            static_cast<double>((std::max)(uint64_t{1}, saturating_mul_u64(waves, par_units)));
    } else {
        out.parallel_efficiency = (spec.placement == PlacementKind::ComputeRoot) ? out.occupancy : 1.0;
    }

    // 2. Spatial tile / tail efficiency along dims 0 and 1.
    auto axis_eff = [](int64_t ext, uint64_t tile) -> double {
        if (ext <= 0 || tile <= 1) {
            return 1.0;
        }
        const uint64_t uext = static_cast<uint64_t>(ext);
        const uint64_t padded = ceil_div_u64(uext, tile) * tile;
        return static_cast<double>(uext) / static_cast<double>((std::max)(uint64_t{1}, padded));
    };
    const double eff_x = !node.root_bounds.empty() ? axis_eff(node.root_bounds[0].extent_est, out.tile_x) : 1.0;
    const double eff_y = node.root_bounds.size() >= 2 ? axis_eff(node.root_bounds[1].extent_est, out.tile_y) : 1.0;
    out.tile_efficiency = eff_x * eff_y;

    // 3. Work / halo recomputation efficiency.
    out.halo_inflation = (std::max)(1.0, fp.recompute_rho);
    out.work_efficiency = 1.0 / out.halo_inflation;

    // 4. Memory coalescing / stride efficiency (unit-stride vs strided/transposed/gather).
    const int cache_line_elems =
        (std::max)(1, hw.cache_hierarchy.cache_line_bytes / (std::max)(1, node.bytes_per_point));
    double coal = 1.0;
    if (const StageAnalysis *sa0 = find_stage_analysis(node, 0)) {
        if (sa0->has_transposed_access && out.tile_x <= 1) {
            coal = 1.0 / static_cast<double>((std::min)(cache_line_elems, 8));
        }
    }
    bool has_gather_in = false;
    for (const EdgeFootprint &ef : node.incoming_edges) {
        if (ef.has_data_dependent_gather) {
            has_gather_in = true;
            break;
        }
    }
    if (has_gather_in) {
        coal *= 1.0 / static_cast<double>((std::min)(cache_line_elems, 4));
    }
    if (!spec.storage_order.empty() && !node.root_bounds.empty() &&
        spec.storage_order[0] != node.root_bounds[0].var) {
        // Non-dim0 stride-1 storage reduces coalescing unless inner loop matches storage_order[0].
        const StageScheduleSpec *st0 = find_stage_spec(spec, 0);
        if (st0 != nullptr && !st0->reorder_vars.empty() &&
            st0->reorder_vars[0].find(spec.storage_order[0]) == std::string::npos) {
            coal *= 0.5;
        }
    }
    out.coalescing_efficiency = std::clamp(coal, 0.05, 1.0);
    out.combined_efficiency =
        out.parallel_efficiency * out.tile_efficiency * out.work_efficiency * out.coalescing_efficiency;
}

// Computes arithmetic intensity, roofline balance, and cache/shared reuse factor for `node`.
void estimate_intensity_and_reuse(const FuncGraphInfo &dag,
                                  const FuncNode &node,
                                  const HardwareModel &hw_model,
                                  FuncEstimate &out) {
    int64_t ops_per_pt = 0;
    int64_t loads_per_pt = 0;
    for (const StageAnalysis &sa : node.stages) {
        ops_per_pt += sa.ops.total_alu_ops();
        loads_per_pt += sa.ops.loads;
    }
    const double bytes_per_pt = static_cast<double>((std::max)(1, node.bytes_per_point));
    const double effective_bytes_per_pt =
        bytes_per_pt * static_cast<double>((std::max<int64_t>)(1, loads_per_pt + 1));
    out.arithmetic_intensity = static_cast<double>((std::max<int64_t>)(1, ops_per_pt)) / effective_bytes_per_pt;

    const double ridge = (std::max)(1e-3, hw_model.costs.ridge_point_ops_per_byte);
    out.ridge_ratio = out.arithmetic_intensity / ridge;
    out.is_memory_bound = (out.ridge_ratio < 1.0);

    // Cache / shared reuse: sum stencil tap counts across outgoing consumers.
    double total_reads = 0.0;
    detail::for_each_direct_consumer_id(dag, node, [&](FuncId cid) {
        if (const FuncNode *cn = dag.node_at(cid)) {
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                const bool match = (ef.producer_idx != kInvalidFuncId) ?
                                       (ef.producer_idx == node.topo_index) :
                                       (ef.producer_name == node.name);
                if (match) {
                    total_reads += static_cast<double>((std::max)(1, ef.call_site_count));
                }
            }
        }
    });
    out.reuse_factor = (std::max)(1.0, total_reads);
}

// Computes register pressure ratio (`est_live_regs / available_regs`) and compile cost proxy.
void estimate_pressure_and_compile_cost(const FuncNode &node,
                                        const FuncScheduleSpec &spec,
                                        const HardwareModel &hw_model,
                                        FuncEstimate &out) {
    const int avail_regs =
        hw_model.caps.is_gpu ?
            (std::max)(1, hw_model.raw_profile.gpu.max_registers_per_thread) :
            (std::max)(1, hw_model.raw_profile.simd.num_vector_registers);
    out.register_pressure = static_cast<double>(out.est_live_regs) / static_cast<double>(avail_regs);

    int64_t ast_ops = 1;
    for (const StageAnalysis &sa : node.stages) {
        ast_ops += sa.ops.total_alu_ops() + sa.ops.loads + sa.ops.stores;
    }
    const int unroll_mult = (std::max)(1, spec.unroll_factor);
    const int num_stages = (std::max)(1, static_cast<int>(node.stages.size()));
    out.compile_cost = static_cast<double>(ast_ops * unroll_mult * num_stages);
}

}  // namespace

ScheduleEstimate estimate_schedule(
    const FuncGraphInfo &dag,
    const TraceReport *trace,
    const ScheduleTree &tree,
    const HardwareModel &hw_model,
    const TuningConfig &tuning,
    int subgraph_id,
    const std::map<std::string, FuncProfileMetrics> *telemetry) {
    ScheduleEstimate est;
    const size_t n = dag.nodes.size();
    est.funcs.resize(n);
    if (n == 0) {
        return est;
    }
    est.simulation = simulate_schedule(dag, trace, tree, hw_model, subgraph_id);

    // Build scope subgraph (whole pipeline if `subgraph_id < 0`).
    Subgraph scope_sg;
    const Subgraph *sg_ptr = nullptr;
    if (subgraph_id >= 0 && static_cast<size_t>(subgraph_id) < dag.subgraphs.size()) {
        sg_ptr = &dag.subgraphs[static_cast<size_t>(subgraph_id)];
    } else {
        scope_sg.id = 0;
        scope_sg.func_indices.resize(n);
        std::iota(scope_sg.func_indices.begin(), scope_sg.func_indices.end(), 0);
        sg_ptr = &scope_sg;
    }

    const HardwareProfile &hw = hw_model.raw_profile;
    const bool is_gpu = hw_model.caps.is_gpu;
    static const TraceReport kEmptyTrace;
    const TraceReport &eff_trace = (trace != nullptr) ? *trace : kEmptyTrace;
    const SubgraphFootprintPlan plan =
        compute_subgraph_footprints(tree, dag, eff_trace, *sg_ptr, hw);
    const SubgraphCostBreakdown cost_breakdown = evaluate_subgraph_cost_breakdown_readonly(
        tree, dag, eff_trace, *sg_ptr, plan, hw_model, tuning.pruner);

    // Aggregate per-kernel GPU shared memory across realized children and stagings.
    std::map<int, uint64_t> kernel_shared;
    if (is_gpu) {
        for (int f_idx : sg_ptr->func_indices) {
            if (f_idx < 0 || static_cast<size_t>(f_idx) >= tree.funcs.size()) {
                continue;
            }
            const FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(f_idx)];
            const auto fp_it = plan.by_func.find(f_idx);
            if (fp_it != plan.by_func.end() && spec.memory_type == MemoryType::GPUShared &&
                spec.placement != PlacementKind::ComputeInline) {
                kernel_shared[fp_it->second.root_host_idx] += fp_it->second.alloc_bytes;
            }
            for (const StagingSpec &vn : spec.stagings) {
                if ((vn.kind == StagingKind::WrapEdge || vn.kind == StagingKind::SplitCone) &&
                    (vn.memory_type == MemoryType::GPUShared ||
                     vn.memory_type == MemoryType::GPUSharedAsync) &&
                    vn.est_bytes > 0) {
                    const FuncId aid = dag.find_node_index(vn.effective_anchor_func());
                    if (aid != kInvalidFuncId) {
                        const auto afp = plan.by_func.find(aid);
                        const int kh = (afp != plan.by_func.end()) ? afp->second.root_host_idx : aid;
                        kernel_shared[kh] += vn.est_bytes;
                    }
                }
            }
        }
    }

    const double sustained_ops_per_ns = (std::max)(1e-6, hw_model.costs.sustained_alu_ops_per_ns);
    const double dram_bw = (std::max)(1e-6, hw_model.costs.dram_bw_bytes_per_ns);

    double occ_weight_sum = 0.0;
    double occ_sum = 0.0;
    double eff_sum = 0.0;

    for (size_t pos = 0; pos < sg_ptr->func_indices.size(); ++pos) {
        const int f_idx = sg_ptr->func_indices[pos];
        if (f_idx < 0 || static_cast<size_t>(f_idx) >= n || static_cast<size_t>(f_idx) >= tree.funcs.size()) {
            continue;
        }
        const FuncNode &node = dag.nodes[static_cast<size_t>(f_idx)];
        const FuncScheduleSpec &spec = tree.funcs[static_cast<size_t>(f_idx)];
        FuncEstimate &fe = est.funcs[static_cast<size_t>(f_idx)];
        fe.func_idx = f_idx;
        if (pos < cost_breakdown.per_func.size()) {
            fe.cost_terms = cost_breakdown.per_func[pos];
        }
        if (spec.placement == PlacementKind::ComputeInline) {
            continue;
        }
        fe.realized = true;
        const auto fp_it = plan.by_func.find(f_idx);
        const PerFuncFootprint fp = (fp_it != plan.by_func.end()) ? fp_it->second : PerFuncFootprint{};
        fe.root_host_idx = fp.root_host_idx;
        fe.tile_x = fp.tile_x;
        fe.tile_y = fp.tile_y;
        fe.alloc_bytes = fp.alloc_bytes;
        fe.active_l1_bytes = fp.active_l1_bytes;
        fe.parallel_trips = (spec.placement == PlacementKind::ComputeRoot) ?
                                estimate_parallel_trips(node, spec, fp.tile_x, fp.tile_y, is_gpu) :
                                1ULL;

        const uint64_t k_smem = kernel_shared.count(f_idx) ? kernel_shared[f_idx] : 0ULL;
        estimate_occupancy(node, spec, fp, k_smem, hw_model, fe);
        estimate_efficiency(node, spec, fp, hw_model, fe);
        estimate_intensity_and_reuse(dag, node, hw_model, fe);
        estimate_pressure_and_compile_cost(node, spec, hw_model, fe);

        // Latency estimate: prefer measured telemetry when provided, else efficiency-adjusted roofline.
        if (telemetry != nullptr) {
            if (const auto tit = telemetry->find(node.name); tit != telemetry->end() && tit->second.time_ns > 0.0) {
                fe.est_ns = tit->second.time_ns;
            }
        }
        if (fe.est_ns <= 0.0) {
            const double pts = static_cast<double>((std::max<int64_t>)(1, node.estimated_root_points));
            const double comp_ns =
                (pts * fe.halo_inflation) / (sustained_ops_per_ns * (std::max)(0.05, fe.combined_efficiency));
            const double mem_ns = (spec.placement == PlacementKind::ComputeRoot) ?
                                      (static_cast<double>((std::max<int64_t>)(1, node.estimated_root_bytes)) /
                                       (dram_bw * (std::max)(0.05, fe.coalescing_efficiency))) :
                                      0.0;
            fe.est_ns = (std::max)(comp_ns, mem_ns);
        }

        est.total_est_ns += fe.est_ns;
        est.total_compile_cost += fe.compile_cost;
        if (spec.placement == PlacementKind::ComputeRoot) {
            const double w = (std::max)(1.0, fe.est_ns);
            occ_weight_sum += w;
            occ_sum += w * fe.occupancy;
            eff_sum += w * fe.combined_efficiency;
        }
        est.bottleneck_order.push_back(f_idx);
    }

    if (occ_weight_sum > 0.0) {
        est.avg_occupancy = occ_sum / occ_weight_sum;
        est.avg_efficiency = eff_sum / occ_weight_sum;
    }
    std::stable_sort(est.bottleneck_order.begin(), est.bottleneck_order.end(),
                     [&](int a, int b) { return est.funcs[a].est_ns > est.funcs[b].est_ns; });
    return est;
}

uint64_t tier_budget_bytes(const HardwareModel &hw_model, const TuningConfig &tuning, MemoryTierId tier) {
    const TacticsConfig &ttune = tuning.tactics;
    uint64_t fallback = ttune.fallback_l2_budget_bytes;
    switch (tier) {
    case MemoryTierId::L1D:
        fallback = ttune.fallback_l1d_budget_bytes;
        break;
    case MemoryTierId::L2:
        fallback = ttune.fallback_l2_budget_bytes;
        break;
    case MemoryTierId::CPUStack:
        fallback = ttune.fallback_stack_budget_bytes;
        break;
    case MemoryTierId::ThreadFastHeap:
        fallback = 16384ULL;
        break;
    case MemoryTierId::GPUShared:
        fallback = ttune.fallback_gpu_shared_budget_bytes;
        break;
    case MemoryTierId::Register:
        fallback = static_cast<uint64_t>((std::max)(16, tuning.grammar.gpu_thread_local_max_bytes));
        break;
    default:
        break;
    }
    return hw_model.memory.effective_budget(tier, fallback);
}

uint64_t shared_merge_budget(uint64_t shared_bytes) {
    return (shared_bytes * 2) / 3;
}

double effective_root_buffer_bytes(const FuncNode &node, const FuncScheduleSpec &spec) {
    std::vector<int64_t> required;
    required.reserve(node.root_bounds.size());
    for (const DimBound &db : node.root_bounds) {
        required.push_back(db.extent_est);
    }
    double buffer_bytes = static_cast<double>(node.bytes_per_point);
    for (int64_t e : round_up_computed_extents(spec, get_pure_storage_args(node), required)) {
        buffer_bytes *= static_cast<double>(e);
    }
    return buffer_bytes;
}

double root_materialization_ns(const HardwareModel &hw_model, int64_t bytes) {
    return evaluate_root_roundtrip_overhead_ns(
        hw_model.costs,
        static_cast<double>(bytes),
        (std::max)(1.0, hw_model.costs.dram_bw_bytes_per_ns),
        /*include_launch_or_barrier=*/true);
}

double estimate_func_alu_per_byte(const FuncNode &node, const FuncProfileMetrics &metrics) {
    int64_t ops_per_pt = 1;
    for (const StageAnalysis &sa : node.stages) {
        ops_per_pt += sa.ops.total_alu_ops() + sa.ops.loads;
    }
    const double total_alu_est =
        static_cast<double>((std::max)(uint64_t{1}, metrics.points_computed)) *
        static_cast<double>(ops_per_pt);
    const double total_bytes_obs =
        static_cast<double>((std::max)(uint64_t{1}, metrics.bytes_loaded + metrics.bytes_stored));
    return total_alu_est / total_bytes_obs;
}

uint64_t estimate_clone_footprint_bytes(const FuncGraphInfo &dag,
                                        const TraceReport *trace,
                                        const FuncNode &pnode,
                                        const FuncNode &hnode,
                                        const FuncScheduleSpec &hspec,
                                        const std::string &store_var,
                                        const std::string &comp_var) {
    const StageScheduleSpec *hst0 = find_stage_spec(hspec, 0);
    if (hst0 == nullptr) {
        return 0;
    }
    // When `store_var != comp_var` (CPU sliding window: `store_at(outer).compute_at(inner)`),
    // Halide folds the sliding dimension to the per-`comp_var` stencil span rounded up to a
    // power of two rather than allocating the entire `store_var` strip.
    const bool is_sliding = !store_var.empty() && !comp_var.empty() && store_var != comp_var;
    const std::string &at_var = is_sliding ? comp_var : (!store_var.empty() ? store_var : comp_var);
    const auto fp = compute_loop_footprint(hnode, trace, *hst0, at_var);
    if (!fp.has_value()) {
        return 0;
    }
    std::vector<int64_t> pbox =
        compute_exact_producer_box_extents(dag, pnode, hnode, fp->pure_box);
    if (is_sliding && pbox.size() >= 2 && pbox[1] > 1) {
        int64_t folded = 1;
        while (folded < pbox[1] && folded < (int64_t{1} << 20)) {
            folded <<= 1;
        }
        pbox[1] = folded;
    }
    return compute_box_bytes(pnode, pbox);
}

std::pair<int, int> choose_balanced_tile_grid(int target_tasks,
                                              int64_t w,
                                              int64_t h,
                                              int64_t min_tile_x) {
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

void diagnose_stage_hardware_checks(const FuncNode &node,
                                    const FuncScheduleSpec &spec,
                                    size_t stage_pos,
                                    bool at_root,
                                    const HardwareModel &hw_model,
                                    std::vector<std::string> &checks_out) {
    if (stage_pos >= spec.stages.size()) {
        return;
    }
    const StageScheduleSpec &st = spec.stages[stage_pos];
    const HardwareProfile &hw = hw_model.raw_profile;
    const bool is_gpu = hw_model.caps.is_gpu;
    const StageLoopMetadata li = compute_stage_loop_metadata(node, spec, stage_pos, at_root);
    const Type t = node.output_types.empty() ? Float(32) : node.output_types[0];
    const int threads = (std::max)(1, hw.core_topology.effective_threads());

    auto origin_of = [&](const std::string &var) {
        auto it = li.origin_dim.find(var);
        return it == li.origin_dim.end() ? var : it->second;
    };
    auto extent_of = [&](const std::string &var) -> int64_t {
        auto it = li.known_extent.find(var);
        return it == li.known_extent.end() ? 0 : it->second;
    };

    int64_t tasks = 1;
    bool tasks_known = true;
    bool any_par = false;
    int64_t gpu_threads = 1;
    bool any_gpu_thread = false;
    for (const LoopBinding &b : st.bindings) {
        const int64_t e = extent_of(b.var);
        const std::string dim = origin_of(b.var);
        switch (b.annotation) {
        case LoopAnnotation::Parallel:
            any_par = true;
            tasks_known = tasks_known && e > 0;
            tasks *= (std::max<int64_t>)(1, e);
            break;
        case LoopAnnotation::Vectorize: {
            const int natural = is_gpu ? 1 : (std::max)(1, hw.simd.natural_lanes(t));
            if (!is_gpu && e > 0 && e < natural) {
                checks_out.push_back("vectors over " + dim + " are " + std::to_string(e) +
                                     " lanes, narrower than the native " + std::to_string(natural) +
                                     " for " + format_type_name(t) + ".");
            }
            break;
        }
        case LoopAnnotation::GPUThread:
        case LoopAnnotation::GPULane:
            any_gpu_thread = true;
            gpu_threads *= (std::max<int64_t>)(1, e);
            break;
        default:
            break;
        }
    }

    if (is_gpu && any_gpu_thread) {
        const int warp = (std::max)(1, hw_model.caps.warp_width);
        if (gpu_threads < warp) {
            checks_out.push_back("blocks have " + std::to_string(gpu_threads) +
                                 " threads, fewer than one " + std::to_string(warp) + "-thread warp.");
        } else if (gpu_threads % warp != 0) {
            checks_out.push_back(std::to_string(gpu_threads) + " threads per block is not a multiple of the " +
                                 std::to_string(warp) + "-thread warp.");
        }
    } else if (!is_gpu && any_par && at_root && st.stage_index == 0 && tasks_known && tasks < threads) {
        checks_out.push_back("only " + std::to_string(tasks) + " parallel tasks for " +
                             std::to_string(threads) + " hardware threads, so some cores sit idle.");
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
