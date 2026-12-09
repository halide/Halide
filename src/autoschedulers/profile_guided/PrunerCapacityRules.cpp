// Pruner capacity rules: L1D / GPU shared-memory working sets (Equation 1), L2 and peak memory
// (Equation 2), and register-pressure unroll caps (Equation 4).

#include "Pruner.h"
#include "PrunerInternal.h"
#include "SaturatingMath.h"
#include "ScheduleState.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

// Fallbacks for hardware fields a profile leaves unset (<= 0).
constexpr uint64_t kDefaultL1dBytes = 32768;
constexpr uint64_t kDefaultL2BytesPerCore = 1048576;
constexpr uint64_t kDefaultThreadStackBytes = 1048576;
constexpr uint64_t kDefaultGpuSharedBytes = 49152;
constexpr int kDefaultMaxThreadsPerThreadgroup = 1024;
constexpr int kDefaultGpuThreadRegisters = 32;

// Per-thread GPU registers the unroll cap assumes are usable, whatever the hardware maximum.
constexpr int kMaxGpuThreadRegisters = 96;

// Stack allocations are capped at a fraction of the thread stack, but never below a page.
constexpr uint64_t kMinStackLimitBytes = 4096;
constexpr uint64_t kThreadStackFractionDivisor = 16;

// The CPU root-loop L1D check evaluates a sub-tile of 4 vectors per row and up to 8 unrolled rows.
constexpr uint64_t kL1EvalVectorsPerRow = 4;
constexpr uint64_t kMaxL1EvalUnrolledRows = 8;

// Inlined producer chains deeper than this contribute no extra loads.
constexpr int kMaxInlineLoadDepth = 8;

// Unroll products saturate here.
constexpr int kMaxUnrollProduct = 1024;

// Small channel loops (`pg_ci*`) of at most this extent share coordinate loads when unrolled.
constexpr int kMaxSharedLoadChannelUnroll = 4;

// Estimates the active inner-loop L1D working-set footprint (in bytes) of `ComputeRoot`
// stage `root_idx` over an `(eval_tx, eval_ty)` sub-tile. Pure function.
uint64_t compute_root_inner_l1_bytes(int root_idx,
                                     uint64_t eval_tx,
                                     uint64_t eval_ty,
                                     const ScheduleTree &candidate,
                                     const FuncGraphInfo &dag,
                                     const Subgraph &sg,
                                     const SubgraphFootprintPlan &plan) {
    const FuncNode &rnode = dag.nodes[root_idx];
    const uint64_t out_bytes = saturating_mul_u64(
        saturating_mul_u64(saturating_mul_u64(eval_tx, eval_ty), extra_dims_extent_u64(rnode)),
        bytes_per_point_u64(rnode));

    std::map<int, std::pair<uint64_t, uint64_t>> leaf_boxes;
    uint64_t ext_in_bytes = 0;
    std::unordered_set<int> visited;
    collect_active_read_leaves(root_idx, eval_tx, eval_ty, candidate, dag,
                               &leaf_boxes, &ext_in_bytes, &visited);

    uint64_t total_l1 = saturating_add_u64(out_bytes, ext_in_bytes);
    const std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    std::unordered_set<int> counted_producers;

    for (const auto &[p_idx, box] : leaf_boxes) {
        const FuncNode &pnode = dag.nodes[p_idx];
        const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
        if (sg_set.count(p_idx) && pspec && pspec->placement == PlacementKind::StoreAtComputeAt &&
            plan.by_func.count(p_idx)) {
            total_l1 = saturating_add_u64(total_l1, plan.by_func.at(p_idx).active_l1_bytes);
        } else {
            uint64_t p_bytes = saturating_mul_u64(
                saturating_mul_u64(saturating_mul_u64(box.first, box.second), extra_dims_extent_u64(pnode)),
                bytes_per_point_u64(pnode));
            p_bytes = (std::min)(p_bytes, estimated_root_bytes_u64(pnode));
            total_l1 = saturating_add_u64(total_l1, p_bytes);
        }
        counted_producers.insert(p_idx);
    }

    for (int f_idx : sg.func_indices) {
        if (f_idx == root_idx || counted_producers.count(f_idx) || !plan.by_func.count(f_idx)) {
            continue;
        }
        const PerFuncFootprint &pfp = plan.by_func.at(f_idx);
        if (pfp.root_host_idx != root_idx) {
            continue;
        }
        const FuncScheduleSpec *pspec = find_spec(candidate, dag.nodes[f_idx]);
        if (pspec && pspec->placement == PlacementKind::ComputeAt) {
            total_l1 = saturating_add_u64(total_l1, pfp.active_l1_bytes);
        }
    }

    return total_l1;
}

// Verifies that every stage of non-inlined GPU Func `node` binds at most `max_threads`
// threads per threadgroup across `GPUThread` and `GPULane` loops. Writes `*rejection` on failure.
bool check_gpu_func_threadgroup_cap(const FuncNode &node,
                                    const FuncScheduleSpec &spec,
                                    const PerFuncFootprint &fp,
                                    uint64_t max_threads,
                                    Rejection *rejection) {
    for (size_t s = 0; s < spec.stages.size(); ++s) {
        const auto var_extents = compute_stage_var_extents(node, spec, s);
        uint64_t threads_product = 1ULL;
        bool has_thread_binding = false;
        for (const auto &b : spec.stages[s].bindings) {
            if (b.annotation != LoopAnnotation::GPUThread &&
                b.annotation != LoopAnnotation::GPULane) {
                continue;
            }
            has_thread_binding = true;
            uint64_t ext = 1ULL;
            const auto it = var_extents.find(b.var);
            if (it != var_extents.end()) {
                ext = it->second;
            } else if (b.var.find('x') != std::string::npos) {
                ext = fp.tile_x;
            } else if (b.var.find('y') != std::string::npos) {
                ext = fp.tile_y;
            }
            threads_product = saturating_mul_u64(threads_product, (std::max)(uint64_t{1}, ext));
        }
        if (has_thread_binding && threads_product > max_threads) {
            std::ostringstream oss;
            oss << "Rule 1 (GPU threads): Func '" << node.name
                << "' stage " << s << " requires " << threads_product
                << " threads/block > max_threads_per_threadgroup (" << max_threads << ")";
            *rejection = {RejectKind::GpuThreads, oss.str()};
            return false;
        }
    }
    return true;
}

// Enforces Equation 1 on GPU candidates: threadgroup thread-count bound and per-kernel
// `GPUShared` memory bound, while annotating `spec->est_l1_bytes`.
bool evaluate_gpu_shared_working_set(ScheduleTree &candidate,
                                     const FuncGraphInfo &dag,
                                     const Subgraph &sg,
                                     const SubgraphFootprintPlan &plan,
                                     const HardwareProfile &hw,
                                     Rejection *rejection) {
    const uint64_t shared_limit = hw.gpu.threadgroup_memory_bytes > 0 ?
                                      hw.gpu.threadgroup_memory_bytes :
                                      kDefaultGpuSharedBytes;
    const uint64_t max_threads = static_cast<uint64_t>(
        hw.gpu.max_threads_per_threadgroup > 0 ? hw.gpu.max_threads_per_threadgroup : kDefaultMaxThreadsPerThreadgroup);

    const int total_nodes = static_cast<int>(dag.nodes.size());
    SharedMemoryLivenessArena shared_arena;
    shared_arena.reset(static_cast<size_t>((std::max)(1, total_nodes)), shared_limit);
    std::set<int> touched_kernels;

    auto block_step_in_kernel = [&](int c_idx, int kernel_idx) -> int {
        return compute_gpu_shared_death_step(dag, candidate, kernel_idx, c_idx, {{c_idx, 0}});
    };

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);

        if (spec->placement != PlacementKind::ComputeInline &&
            !check_gpu_func_threadgroup_cap(node, *spec, fp, max_threads, rejection)) {
            return false;
        }

        for (const VirtualStageSpec &vn : spec->virtual_nodes) {
            if (vn.kind == VirtualNodeKind::WrapEdge && vn.est_bytes > 0 &&
                (vn.memory_type == MemoryType::GPUShared ||
                 vn.memory_type == MemoryType::GPUSharedAsync)) {
                int cons_kernel = fp.root_host_idx;
                int birth = f_idx;
                int death = cons_kernel >= 0 ? cons_kernel : f_idx;
                if (const FuncNode *an = dag.find_node(vn.effective_anchor_func())) {
                    cons_kernel = resolve_root_host_index(an->topo_index, candidate, dag);
                    birth = (spec->placement == PlacementKind::ComputeInline ||
                             spec->placement == PlacementKind::ComputeRoot) ?
                                an->topo_index :
                                f_idx;
                    death = block_step_in_kernel(an->topo_index, cons_kernel);
                } else if (!vn.consumer_funcs.empty()) {
                    if (const FuncNode *cn = dag.find_node(vn.consumer_funcs[0])) {
                        cons_kernel = resolve_root_host_index(cn->topo_index, candidate, dag);
                        birth = block_step_in_kernel(cn->topo_index, cons_kernel);
                        death = birth;
                    }
                }
                const int eff_kernel = std::clamp(cons_kernel, 0, (std::max)(0, total_nodes - 1));
                shared_arena.reserve(eff_kernel, birth, death, vn.est_bytes);
                touched_kernels.insert(eff_kernel);
            }
        }

        if (spec->memory_type == MemoryType::GPUShared &&
            spec->placement != PlacementKind::ComputeInline) {
            const uint64_t shmem =
                fp.alloc_bytes > 0 ?
                    fp.alloc_bytes :
                    saturating_mul_u64(saturating_mul_u64(fp.req_tx, fp.req_ty),
                                       saturating_mul_u64(extra_dims_extent_u64(node), bytes_per_point_u64(node)));
            spec->est_l1_bytes = shmem;
            const auto read_sites = collect_effective_read_sites(dag, candidate, f_idx);
            const int death_step =
                compute_gpu_shared_death_step(dag, candidate, fp.root_host_idx, f_idx, read_sites);
            const int eff_kernel = std::clamp(fp.root_host_idx, 0, (std::max)(0, total_nodes - 1));
            shared_arena.reserve(eff_kernel, f_idx, death_step, shmem);
            touched_kernels.insert(eff_kernel);
        } else if (spec->placement == PlacementKind::ComputeRoot) {
            spec->est_l1_bytes =
                compute_root_inner_l1_bytes(f_idx, fp.tile_x, fp.tile_y, candidate, dag, sg, plan);
        } else {
            spec->est_l1_bytes = fp.active_l1_bytes;
        }
    }

    for (int kernel_idx : touched_kernels) {
        const uint64_t total_shared =
            (kernel_idx >= 0 && static_cast<size_t>(kernel_idx) < shared_arena.peak_per_root.size()) ?
                shared_arena.peak_per_root[static_cast<size_t>(kernel_idx)] :
                0ULL;
        if (total_shared > shared_limit) {
            const std::string kname =
                (kernel_idx >= 0 && static_cast<size_t>(kernel_idx) < dag.nodes.size()) ?
                    dag.nodes[kernel_idx].name :
                    "subgraph";
            std::ostringstream oss;
            oss << "Rule 1 (GPU shared memory): kernel '" << kname
                << "' uses " << total_shared << " B > threadgroup_memory_bytes ("
                << shared_limit << " B)";
            *rejection = {RejectKind::GpuSharedMemory, oss.str()};
            return false;
        }
    }
    return true;
}

// Enforces Equation 1 on CPU candidates: Stack allocation cap, inner `xo` subtile L1D cap,
// and `ComputeRoot` inner scanline/unrolled-row working-set cap (with single-row soft grace),
// while annotating `spec->est_l1_bytes`.
bool evaluate_cpu_l1_working_set(ScheduleTree &candidate,
                                 const FuncGraphInfo &dag,
                                 const Subgraph &sg,
                                 const SubgraphFootprintPlan &plan,
                                 const HardwareProfile &hw,
                                 Rejection *rejection,
                                 const TuningConfig &tuning) {
    const uint64_t l1d_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                   hw.cache_hierarchy.l1d_bytes_per_core :
                                   kDefaultL1dBytes;
    const uint64_t l1d_budget =
        static_cast<uint64_t>(tuning.grammar.l1d_budget_fraction * static_cast<double>(l1d_bytes));
    const uint64_t thread_stack = hw.core_topology.thread_stack_bytes > 0 ?
                                      hw.core_topology.thread_stack_bytes :
                                      kDefaultThreadStackBytes;
    const uint64_t os_stack_limit = (std::max)(kMinStackLimitBytes, thread_stack / kThreadStackFractionDivisor);
    const uint64_t stack_limit = (std::min)({l1d_budget, tuning.pruner.stack_hard_cap_bytes, os_stack_limit});

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);

        if (spec->placement == PlacementKind::ComputeInline) {
            spec->est_l1_bytes = 0;
            continue;
        }

        if (spec->placement == PlacementKind::ComputeAt ||
            spec->placement == PlacementKind::StoreAtComputeAt) {
            spec->est_l1_bytes = fp.active_l1_bytes;
            if (spec->memory_type == MemoryType::Stack && fp.alloc_bytes > stack_limit) {
                spec->memory_type = MemoryType::Auto;
                spec->hoist_storage = true;
            }
            const bool is_inner_xo = (spec->compute_at_var.find("xo") != std::string::npos);
            if (spec->placement == PlacementKind::ComputeAt && is_inner_xo &&
                fp.active_l1_bytes > l1d_budget) {
                std::ostringstream oss;
                oss << "Rule 1 (CPU L1D cap): inner ComputeAt tile for '" << node.name
                    << "' requires " << fp.active_l1_bytes << " B > " << std::fixed << std::setprecision(2)
                    << tuning.grammar.l1d_budget_fraction << " * L1D (" << l1d_budget << " B)";
                *rejection = {RejectKind::CpuL1Cap, oss.str()};
                return false;
            }
            continue;
        }

        uint64_t inner_eval_ty = 1ULL;
        if (!spec->stages.empty()) {
            for (const auto &b : spec->stages[0].bindings) {
                if (b.annotation == LoopAnnotation::Unroll && b.var.find("yi") != std::string::npos) {
                    inner_eval_ty = (std::min)(fp.tile_y, kMaxL1EvalUnrolledRows);
                    break;
                }
            }
        }
        const uint64_t nat_lanes_root =
            static_cast<uint64_t>((std::max)(1, hw.simd.natural_lanes(primary_type(node))));
        const uint64_t inner_eval_tx = (std::min)(fp.tile_x, nat_lanes_root * kL1EvalVectorsPerRow);
        const uint64_t ws_l1 = compute_root_inner_l1_bytes(
            f_idx, (std::max)(uint64_t{1}, inner_eval_tx), inner_eval_ty, candidate, dag, sg, plan);
        spec->est_l1_bytes = ws_l1;

        uint64_t effective_l1_limit = l1d_budget;
        if (inner_eval_ty == 1) {
            // Soft grace when Ty == 1 prevents false rejection of irreducible wide scanlines.
            const uint64_t min_tx = (std::min)(inner_eval_tx, nat_lanes_root * uint64_t{2});
            const uint64_t min_row_ws = compute_root_inner_l1_bytes(
                f_idx, (std::max)(uint64_t{1}, min_tx), uint64_t{1}, candidate, dag, sg, plan);
            effective_l1_limit =
                (std::max)(l1d_budget, saturating_add_u64(min_row_ws, l1d_bytes / uint64_t{2}));
        }

        if (ws_l1 > effective_l1_limit) {
            std::ostringstream oss;
            oss << "Rule 1 (CPU L1D cap): root loop '" << node.name
                << "' tile (" << fp.tile_x << "x" << fp.tile_y << ") working set "
                << ws_l1 << " B > L1D budget (" << effective_l1_limit << " B)";
            *rejection = {RejectKind::CpuL1Cap, oss.str()};
            return false;
        }
    }

    return true;
}

struct SubgraphL2Accounting {
    std::map<int, uint64_t> nested_l2_per_root;
    std::map<int, uint64_t> nested_heap_per_root;
    uint64_t total_root_alloc_bytes = 0;
};

// Annotates `est_l2_bytes` on non-root Funcs in `sg` and aggregates per-root nested L2/heap
// footprints plus total `ComputeRoot` and `.rfactor()` buffer allocations.
SubgraphL2Accounting accumulate_subgraph_l2_footprints(ScheduleTree &candidate,
                                                       const FuncGraphInfo &dag,
                                                       const Subgraph &sg,
                                                       const SubgraphFootprintPlan &plan,
                                                       bool is_gpu) {
    SubgraphL2Accounting acc;
    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);

        if (spec->placement == PlacementKind::ComputeInline) {
            spec->est_l2_bytes = 0;
            continue;
        }

        if (spec->placement == PlacementKind::ComputeAt ||
            spec->placement == PlacementKind::StoreAtComputeAt) {
            spec->est_l2_bytes = fp.alloc_bytes;
            if (!is_gpu || spec->memory_type != MemoryType::GPUShared) {
                acc.nested_l2_per_root[fp.root_host_idx] =
                    saturating_add_u64(acc.nested_l2_per_root[fp.root_host_idx], fp.alloc_bytes);
                if (spec->memory_type != MemoryType::Stack &&
                    spec->memory_type != MemoryType::Register &&
                    spec->memory_type != MemoryType::GPUShared) {
                    acc.nested_heap_per_root[fp.root_host_idx] =
                        saturating_add_u64(acc.nested_heap_per_root[fp.root_host_idx], fp.alloc_bytes);
                }
            }
            continue;
        }

        if (!node.is_output) {
            acc.total_root_alloc_bytes =
                saturating_add_u64(acc.total_root_alloc_bytes, estimated_root_bytes_u64(node));
        }
        for (const auto &st : spec->stages) {
            if (st.rfactor.enabled) {
                const uint64_t rf_factor = static_cast<uint64_t>((std::max)(1, st.rfactor.factor));
                acc.total_root_alloc_bytes = saturating_add_u64(
                    acc.total_root_alloc_bytes,
                    saturating_mul_u64(estimated_root_bytes_u64(node), rf_factor));
            }
        }
    }
    return acc;
}

// Sums load operations from `ComputeInline` producers transitively inlined into `node`
// (bounded to depth 8). Pure function.
int64_t sum_inlined_loads(const FuncNode &node,
                          const ScheduleTree &candidate,
                          const FuncGraphInfo &dag,
                          int depth = 0) {
    if (depth > kMaxInlineLoadDepth) {
        return 0;
    }
    int64_t extra_loads = 0;
    for (const std::string &pname : node.producers) {
        const FuncNode *pnode = dag.find_node(pname);
        if (!pnode) {
            continue;
        }
        const FuncScheduleSpec *pspec = find_spec(candidate, *pnode);
        if (pspec && pspec->placement == PlacementKind::ComputeInline) {
            for (const auto &pst : pnode->stages) {
                extra_loads += pst.ops.loads;
            }
            extra_loads += sum_inlined_loads(*pnode, candidate, dag, depth + 1);
        }
    }
    return extra_loads;
}

struct StageUnrollFactors {
    int spatial_unroll = 1;
    int channel_unroll = 1;
    int rvar_unroll = 1;
};

// Computes effective spatial, small-channel (`pg_ci*`), and RVar unroll products for stage `s`
// of `node`. Pure function.
StageUnrollFactors compute_stage_unroll_factors(const FuncNode &node,
                                                const FuncScheduleSpec &spec,
                                                size_t s) {
    StageUnrollFactors uf;
    uf.spatial_unroll = (s == 0) ? (std::max)(1, spec.unroll_factor) : 1;
    if (s >= spec.stages.size()) {
        return uf;
    }

    const auto var_extents = compute_stage_var_extents(node, spec, s);
    int binding_spatial_prod = 1;
    for (const auto &b : spec.stages[s].bindings) {
        if (b.annotation != LoopAnnotation::Unroll) {
            continue;
        }
        int ext = 1;
        const auto it = var_extents.find(b.var);
        if (it != var_extents.end()) {
            ext = static_cast<int>((std::min)(it->second, static_cast<uint64_t>(kMaxUnrollProduct)));
        }
        if (b.is_rvar) {
            uf.rvar_unroll = (std::min)(kMaxUnrollProduct, uf.rvar_unroll * (std::max)(1, ext));
        } else if (b.var.rfind("pg_ci", 0) == 0 && ext <= kMaxSharedLoadChannelUnroll) {
            // Small channel unrolling (`0..3`) shares spatial/coordinate loads via CSE.
            uf.channel_unroll = (std::max)(uf.channel_unroll, ext);
        } else {
            binding_spatial_prod = (std::min)(kMaxUnrollProduct, binding_spatial_prod * (std::max)(1, ext));
        }
    }
    uf.spatial_unroll = (std::max)(uf.spatial_unroll, binding_spatial_prod);
    return uf;
}

// Verifies stage `s` of `node` stays within vector/thread live-SSA register pressure and RDom
// unroll bounds. Writes `*rejection` and returns false on violation.
bool check_stage_register_unroll_cap(const FuncGraphInfo &dag,
                                     const FuncNode &node,
                                     const FuncScheduleSpec &spec,
                                     size_t s,
                                     int tuple_elems,
                                     int64_t inlined_loads,
                                     int available_regs,
                                     const TuningConfig &tuning,
                                     Rejection *rejection) {
    const bool is_assoc_fma_reduction =
        (s < node.stages.size() && !node.stages[s].rvars.empty() &&
         !node.stages[s].has_scatter_store && !node.stages[s].has_sequential_self_dep);
    const bool feeds_contraction_consumer = [&]() {
        if (s != 0 || (!node.is_output && node.consumers.size() != 1)) {
            return false;
        }
        if (!node.consumers.empty()) {
            const FuncNode *cn = dag.find_node(node.consumers[0]);
            if (cn != nullptr && cn->stages.empty()) {
                return false;
            }
        }
        for (const std::string &pname : node.producers) {
            const FuncNode *pn = dag.find_node(pname);
            if (pn && pn->stages.size() >= 2 && !pn->stages.back().rvars.empty()) {
                return true;
            }
        }
        return node.stages.size() >= 2 && !node.stages.back().rvars.empty();
    }();

    int base_live_ssa = (s < node.stages.size() && node.stages[s].live_ssa_values > 0) ?
                            node.stages[s].live_ssa_values :
                            (tuple_elems + 2);
    if (s == 0 && inlined_loads > 0) {
        base_live_ssa += static_cast<int>((std::min)(inlined_loads, int64_t{4}));
    }
    const int max_simultaneous = (std::max)(2, available_regs / 2);
    const int live_vectors_per_iter = std::clamp(base_live_ssa, 2, (std::min)(8, max_simultaneous));

    const StageUnrollFactors uf = compute_stage_unroll_factors(node, spec, s);
    const int reg_budget = (std::max)(2, static_cast<int>(std::floor(tuning.pruner.register_total_utilization_cap *
                                                                     static_cast<double>(available_regs))));
    int max_unroll = (std::max)(1, static_cast<int>(std::floor(tuning.grammar.register_accum_utilization_cap *
                                                               static_cast<double>(available_regs) /
                                                               static_cast<double>(live_vectors_per_iter))));
    int total_live_regs =
        uf.spatial_unroll * live_vectors_per_iter + (uf.channel_unroll - 1) * tuple_elems;

    const bool is_gpu_register_tile =
        (spec.memory_type == MemoryType::Register && spec.placement == PlacementKind::ComputeAt);
    int eff_reg_budget = reg_budget;
    if (is_assoc_fma_reduction || feeds_contraction_consumer || is_gpu_register_tile) {
        // Register-promoted subtiles, associative FMA micro-kernels, and their 1-to-1 epilogues hold
        // 1 register per `(ux, uy, uc)` element plus 2 streaming operand temporaries (`12 + 2 <= 15` on AVX2).
        max_unroll = (std::max)(1, available_regs - 3);
        eff_reg_budget = (std::max)(reg_budget, available_regs - 1);
        total_live_regs = uf.spatial_unroll * uf.channel_unroll * tuple_elems + 2;
    }
    if ((uf.spatial_unroll > 1 || uf.channel_unroll > 1) &&
        (uf.spatial_unroll > max_unroll || total_live_regs > eff_reg_budget)) {
        std::ostringstream oss;
        oss << "Rule 4 (Register pressure unroll cap): Func '" << node.name
            << "' stage " << s << " spatial unroll " << uf.spatial_unroll
            << " (channel_unroll=" << uf.channel_unroll << ", live_regs=" << total_live_regs
            << ") > RegBudget (" << reg_budget << ", Regs=" << available_regs << ")";
        *rejection = {RejectKind::RegisterUnroll, oss.str()};
        return false;
    }

    const int max_rvar_unroll = (std::max)(tuning.pruner.max_rvar_unroll, max_unroll * 4);
    if (uf.rvar_unroll > max_rvar_unroll) {
        std::ostringstream oss;
        oss << "Rule 4 (RDom unroll cap): Func '" << node.name
            << "' stage " << s << " RVar unroll " << uf.rvar_unroll
            << " > cap (" << max_rvar_unroll << ")";
        *rejection = {RejectKind::RDomUnroll, oss.str()};
        return false;
    }
    return true;
}

}  // namespace

bool evaluate_l1_and_gpu_shared(ScheduleTree &candidate,
                                const FuncGraphInfo &dag,
                                const Subgraph &sg,
                                const SubgraphFootprintPlan &plan,
                                const HardwareProfile &hw,
                                bool is_gpu,
                                Rejection *rejection,
                                const TuningConfig &tuning) {
    if (is_gpu) {
        return evaluate_gpu_shared_working_set(candidate, dag, sg, plan, hw, rejection);
    }
    return evaluate_cpu_l1_working_set(candidate, dag, sg, plan, hw, rejection, tuning);
}

uint64_t estimate_parallel_trips(const FuncNode &node,
                                 const FuncScheduleSpec &spec,
                                 uint64_t tx,
                                 uint64_t ty,
                                 bool is_gpu) {
    if (spec.stages.empty()) {
        return 1ULL;
    }
    const auto var_extents = compute_stage_var_extents(node, spec, 0);
    const LoopAnnotation target_ann = is_gpu ? LoopAnnotation::GPUBlock : LoopAnnotation::Parallel;
    const uint64_t w = dim_extent_u64(node, 0);
    const uint64_t h = dim_extent_u64(node, 1);

    uint64_t trips = 1ULL;
    bool found = false;
    for (const auto &b : spec.stages[0].bindings) {
        if (b.annotation != target_ann) {
            continue;
        }
        found = true;
        const auto it = var_extents.find(b.var);
        uint64_t ext = 1ULL;
        if (it != var_extents.end()) {
            ext = it->second;
        } else if (b.var.find("tile") != std::string::npos ||
                   b.var.find("fused") != std::string::npos) {
            ext = saturating_mul_u64(ceil_div_u64(w, tx), ceil_div_u64(h, ty));
        } else if (!b.var.empty() && b.var[0] == 'y') {
            ext = ceil_div_u64(h, ty);
        } else if (!b.var.empty() && b.var[0] == 'x') {
            ext = ceil_div_u64(w, tx);
        } else {
            ext = (std::max)(uint64_t{1}, ceil_div_u64(h, ty));
        }
        trips = saturating_mul_u64(trips, (std::max)(uint64_t{1}, ext));
    }
    return found ? (std::max)(uint64_t{1}, trips) : 1ULL;
}

bool evaluate_l2_and_memory_limit(ScheduleTree &candidate,
                                  const FuncGraphInfo &dag,
                                  const Subgraph &sg,
                                  const SubgraphFootprintPlan &plan,
                                  const HardwareProfile &hw,
                                  bool is_gpu,
                                  uint64_t memory_limit_bytes,
                                  Rejection *rejection,
                                  const TuningConfig &tuning) {
    const int smt = (std::max)(1, hw.core_topology.smt_threads_per_core);
    const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                  (std::max)(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                  1;
    const uint64_t n_shared_threads = static_cast<uint64_t>(cluster_cores * smt);
    const uint64_t l2_capacity = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                     hw.cache_hierarchy.l2_bytes_per_core :
                                     kDefaultL2BytesPerCore;
    const double effective_sharers =
        static_cast<double>(cluster_cores) * (smt > 1 ? tuning.grammar.l2_smt_sharer_factor : 1.0);
    const uint64_t l2_budget_per_thread = (std::max)(uint64_t{1},
                                                     static_cast<uint64_t>((tuning.grammar.l2_budget_fraction * static_cast<double>(l2_capacity)) /
                                                                           (std::max)(1e-3, effective_sharers)));

    SubgraphL2Accounting acc = accumulate_subgraph_l2_footprints(candidate, dag, sg, plan, is_gpu);

    uint64_t max_concurrent_thread_heap_bytes = 0;
    const uint64_t eff_threads = static_cast<uint64_t>((std::max)(1, hw.core_topology.effective_threads()));

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement != PlacementKind::ComputeRoot) {
            continue;
        }
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);
        const uint64_t nested_l2 = acc.nested_l2_per_root[f_idx];
        const uint64_t own_tile_bytes = saturating_mul_u64(
            saturating_mul_u64(saturating_mul_u64(fp.tile_x, fp.tile_y), extra_dims_extent_u64(node)),
            bytes_per_point_u64(node));
        spec->est_l2_bytes = saturating_add_u64(nested_l2, own_tile_bytes);

        if (!is_gpu && nested_l2 > l2_budget_per_thread) {
            std::ostringstream oss;
            oss << "Rule 2 (Cluster L2 cap): per-thread tile/line buffers in '" << node.name
                << "' require " << nested_l2 << " B > L2 budget/thread ("
                << l2_budget_per_thread << " B across " << n_shared_threads << " shared threads)";
            *rejection = {RejectKind::L2Cap, oss.str()};
            return false;
        }

        const uint64_t par_trips = estimate_parallel_trips(node, *spec, fp.tile_x, fp.tile_y, is_gpu);
        const uint64_t active_workers = is_gpu ? 1ULL : (std::min)(par_trips, eff_threads);
        const uint64_t root_thread_heap = saturating_mul_u64(active_workers, acc.nested_heap_per_root[f_idx]);
        max_concurrent_thread_heap_bytes = (std::max)(max_concurrent_thread_heap_bytes, root_thread_heap);
    }

    if (!is_gpu) {
        for (const auto &[host_idx, nested_l2] : acc.nested_l2_per_root) {
            (void)host_idx;
            if (nested_l2 > l2_budget_per_thread) {
                std::ostringstream oss;
                oss << "Rule 2 (Cluster L2 cap): nested tile/line buffers require "
                    << nested_l2 << " B > L2 budget/thread (" << l2_budget_per_thread << " B)";
                *rejection = {RejectKind::L2Cap, oss.str()};
                return false;
            }
        }
    }

    if (memory_limit_bytes > 0) {
        const uint64_t peak_bytes =
            saturating_add_u64(acc.total_root_alloc_bytes, max_concurrent_thread_heap_bytes);
        if (peak_bytes > memory_limit_bytes) {
            std::ostringstream oss;
            oss << "Rule 2 (Memory limit): peak subgraph allocation " << peak_bytes
                << " B exceeds memory_limit_bytes (" << memory_limit_bytes << " B)";
            *rejection = {RejectKind::MemoryLimit, oss.str()};
            return false;
        }
    }

    return true;
}

bool evaluate_register_unroll_cap(const ScheduleTree &candidate,
                                  const FuncGraphInfo &dag,
                                  const Subgraph &sg,
                                  const HardwareProfile &hw,
                                  bool is_gpu,
                                  Rejection *rejection,
                                  const TuningConfig &tuning) {
    const int cpu_vec_regs = (std::max)(1, hw.simd.num_vector_registers);
    const int gpu_thread_regs = hw.gpu.max_registers_per_thread > 0 ?
                                    (std::min)(kMaxGpuThreadRegisters, hw.gpu.max_registers_per_thread) :
                                    kDefaultGpuThreadRegisters;
    const int available_regs = is_gpu ? (std::max)(cpu_vec_regs, gpu_thread_regs) : cpu_vec_regs;

    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        const FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec || spec->placement == PlacementKind::ComputeInline) {
            continue;
        }

        const int tuple_elems = (std::max)(1, node.num_tuple_elements);
        const int64_t inlined_loads = sum_inlined_loads(node, candidate, dag);
        const size_t num_stages = (std::max)(size_t{1}, node.stages.size());
        for (size_t s = 0; s < num_stages; ++s) {
            if (!check_stage_register_unroll_cap(
                    dag, node, *spec, s, tuple_elems, inlined_loads, available_regs, tuning, rejection)) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
