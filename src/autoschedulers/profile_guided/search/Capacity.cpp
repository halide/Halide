#include "search/Capacity.h"

#include "ASLog.h"
#include "analysis/Dataflow.h"
#include "schedule/RealizationTree.h"
#include "schedule/Simulation.h"
#include "util/FuncBitSet.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr int kDefaultMaxThreadsPerThreadgroup = 1024;
constexpr int kDefaultGpuThreadRegisters = 32;
constexpr int kMaxGpuThreadRegisters = 96;
constexpr uint64_t kMinStackLimitBytes = 4096;
constexpr uint64_t kL1EvalVectorsPerRow = 4;
constexpr uint64_t kMaxL1EvalUnrolledRows = 8;
constexpr int kMaxInlineLoadDepth = 8;
constexpr int kMaxUnrollProduct = 1024;
constexpr int kMaxSharedLoadChannelUnroll = 4;
constexpr int kDefaultTlbEntries = 1024;

struct CpuCacheBudgets {
    uint64_t l1d_bytes = 0;
    uint64_t l1d_budget = 0;
    uint64_t stack_limit = 0;
    uint64_t l2_budget_per_thread = 1;
    uint64_t l2_budget_per_core = 1;
    uint64_t n_shared_threads = 1;
    uint64_t p_cores = 1;
    uint64_t eff_threads = 1;
    uint64_t page_size = kDefaultPageSizeBytes;
    uint64_t tlb_budget = 1;
};

template<typename Tree>
auto lookup_sg_func(const FuncGraphInfo &dag, Tree &tree, int f_idx)
    -> std::pair<const FuncNode *, decltype(tree.spec_for(std::declval<const FuncNode &>()))> {
    const FuncNode *node = dag.node_at(f_idx);
    return {node, node ? tree.spec_for(*node) : nullptr};
}

int root_host_from_sinks(FuncId fid,
                         const std::vector<FuncId> &group_sinks,
                         const ScheduleTree &candidate,
                         const FuncGraphInfo &dag) {
    if (fid >= 0 && static_cast<size_t>(fid) < group_sinks.size() &&
        group_sinks[static_cast<size_t>(fid)] >= 0) {
        return group_sinks[static_cast<size_t>(fid)];
    }
    return resolve_root_host_index(fid, candidate, dag);
}

CpuCacheBudgets compute_cpu_cache_budgets(const HardwareModel &hw_model,
                                          bool is_gpu,
                                          const TuningConfig &tuning) {
    const HardwareProfile &hw = hw_model.raw_profile;
    CpuCacheBudgets b;
    const MemoryTierSpec *l1_tier = hw_model.memory.find_tier(MemoryTierId::L1D);
    b.l1d_bytes = (l1_tier && l1_tier->capacity_bytes > 0) ?
                      l1_tier->capacity_bytes :
                      (hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                           hw.cache_hierarchy.l1d_bytes_per_core :
                           tuning.pruner.default_l1d_bytes);
    b.l1d_budget = hw_model.memory.effective_budget(
        MemoryTierId::L1D,
        static_cast<uint64_t>(tuning.grammar.l1d_budget_fraction * static_cast<double>(b.l1d_bytes)));

    const uint64_t thread_stack = hw.core_topology.thread_stack_bytes > 0 ?
                                      hw.core_topology.thread_stack_bytes :
                                      tuning.pruner.default_thread_stack_bytes;
    const uint64_t os_stack_limit = (std::max)({
        kMinStackLimitBytes,
        hw_model.memory.effective_budget(MemoryTierId::CPUStack),
        static_cast<uint64_t>(tuning.grammar.stack_thread_fraction * static_cast<double>(thread_stack)),
    });
    b.stack_limit = (std::min)({b.l1d_budget, tuning.pruner.stack_hard_cap_bytes, os_stack_limit});

    const int smt = (std::max)(1, hw.core_topology.smt_threads_per_core);
    const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                  (std::max)(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                  1;
    b.n_shared_threads = static_cast<uint64_t>(cluster_cores * smt);
    const uint64_t l2_cap = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                hw.cache_hierarchy.l2_bytes_per_core :
                                tuning.pruner.default_l2_bytes;
    const double eff_sharers =
        static_cast<double>(cluster_cores) * (smt > 1 ? tuning.grammar.l2_smt_sharer_factor : 1.0);
    const uint64_t fallback_l2 = static_cast<uint64_t>(
        (tuning.grammar.l2_budget_fraction * static_cast<double>(l2_cap)) / (std::max)(1e-3, eff_sharers));
    b.l2_budget_per_thread = (std::max)(uint64_t{1}, is_gpu ? fallback_l2 : hw_model.memory.effective_budget(MemoryTierId::L2, fallback_l2));
    b.l2_budget_per_core = (std::max)(uint64_t{1},
                                      static_cast<uint64_t>((tuning.grammar.l2_budget_fraction * static_cast<double>(l2_cap)) /
                                                            static_cast<double>(cluster_cores)));
    b.eff_threads = static_cast<uint64_t>((std::max)(1, hw.core_topology.effective_threads()));
    b.p_cores = static_cast<uint64_t>((std::max)(1, hw.core_topology.performance_cores > 0 ?
                                                        hw.core_topology.performance_cores :
                                                        hw.core_topology.effective_threads()));
    b.page_size = static_cast<uint64_t>(
        hw.cache_hierarchy.page_size_bytes > 0 ? hw.cache_hierarchy.page_size_bytes : kDefaultPageSizeBytes);
    const uint64_t tlb_entries = static_cast<uint64_t>(
        hw.cache_hierarchy.tlb_entries > 0 ? hw.cache_hierarchy.tlb_entries : kDefaultTlbEntries);
    b.tlb_budget = (std::max)(uint64_t{1},
                              static_cast<uint64_t>(std::floor(tuning.pruner.tlb_utilization_cap * static_cast<double>(tlb_entries))));
    return b;
}

const SimulatedLoop *find_simulated_loop(const SimulatedStage &sim, const std::string &var) {
    if (!sim.valid) {
        return nullptr;
    }
    const auto it = std::find_if(sim.inner_to_outer.begin(), sim.inner_to_outer.end(),
                                 [&](const SimulatedLoop &sl) { return sl.var == var; });
    return it != sim.inner_to_outer.end() ? &(*it) : nullptr;
}

uint64_t active_inner_extra_extent_u64(const FuncNode &node, const FuncScheduleSpec *spec) {
    if (node.root_bounds.size() <= 2) {
        return 1ULL;
    }
    const StageScheduleSpec *st0 = spec ? find_stage_spec(*spec, 0) : nullptr;
    const SimulatedStage sim = st0 ? simulate_stage_loops(node, nullptr, *st0) : SimulatedStage{false, {}};
    uint64_t prod = 1ULL;
    for (size_t d = 2; d < node.root_bounds.size(); ++d) {
        const uint64_t ext = dim_extent_u64(node, d);
        if (ext <= static_cast<uint64_t>(kMaxSharedLoadChannelUnroll)) {
            prod = saturating_mul_u64(prod, ext);
            continue;
        }
        uint64_t live = 1ULL;
        for (const SimulatedLoop &sl : sim.inner_to_outer) {
            if ((sl.annotation == LoopAnnotation::Unroll || sl.annotation == LoopAnnotation::Vectorize) &&
                sl.origin_dim == static_cast<int>(d)) {
                live = (std::max)(live, (std::min)(ext, static_cast<uint64_t>((std::max<int64_t>)(1, sl.total_extent_est))));
            }
        }
        prod = saturating_mul_u64(prod, live);
    }
    return prod;
}

struct SubgraphQueryCtx {
    const ScheduleTree &candidate;
    const FuncGraphInfo &dag;
    const Subgraph &sg;
    const SubgraphFootprintPlan &plan;
};

struct RootReadCone {
    std::map<int, std::pair<uint64_t, uint64_t>> leaf_boxes;
    uint64_t ext_tile_bytes = 0;
};

RootReadCone collect_root_read_cone(FuncId root_idx,
                                    uint64_t eval_tx,
                                    uint64_t eval_ty,
                                    const ScheduleTree &candidate,
                                    const FuncGraphInfo &dag) {
    RootReadCone cone;
    std::unordered_set<int> visited;
    collect_active_read_leaves(root_idx, eval_tx, eval_ty, candidate, dag,
                               &cone.leaf_boxes, &cone.ext_tile_bytes, &visited);
    return cone;
}

uint64_t compute_root_inner_l1_bytes(FuncId root_idx,
                                     uint64_t eval_tx,
                                     uint64_t eval_ty,
                                     const SubgraphQueryCtx &q) {
    const auto [rnode, rspec] = lookup_sg_func(q.dag, q.candidate, root_idx);
    if (!rnode) {
        return 0;
    }
    const uint64_t out_bytes = saturating_mul_u64(
        saturating_mul_u64(saturating_mul_u64(eval_tx, eval_ty),
                           active_inner_extra_extent_u64(*rnode, rspec)),
        bytes_per_point_u64(*rnode));

    const RootReadCone cone = collect_root_read_cone(root_idx, eval_tx, eval_ty, q.candidate, q.dag);
    uint64_t total_l1 = saturating_add_u64(out_bytes, cone.ext_tile_bytes);
    const FuncBitSet sg_mask = q.sg.member_mask();
    FuncBitSet counted_producers(q.dag.nodes.size());

    for (const auto &[p_idx, box] : cone.leaf_boxes) {
        const auto [pnode, pspec] = lookup_sg_func(q.dag, q.candidate, p_idx);
        if (!pnode) {
            continue;
        }
        if (sg_mask.test(p_idx) && pspec && pspec->placement == PlacementKind::StoreAtComputeAt &&
            q.plan.by_func.count(p_idx)) {
            total_l1 = saturating_add_u64(total_l1, q.plan.by_func.at(p_idx).active_l1_bytes);
        } else {
            uint64_t p_bytes = saturating_mul_u64(
                saturating_mul_u64(saturating_mul_u64(box.first, box.second),
                                   active_inner_extra_extent_u64(*pnode, pspec)),
                bytes_per_point_u64(*pnode));
            total_l1 = saturating_add_u64(total_l1, (std::min)(p_bytes, estimated_root_bytes_u64(*pnode)));
        }
        counted_producers.set(p_idx);
    }

    for (int f_idx : q.sg.func_indices) {
        if (f_idx == root_idx || counted_producers.test(f_idx) || !q.plan.by_func.count(f_idx)) {
            continue;
        }
        const PerFuncFootprint &pfp = q.plan.by_func.at(f_idx);
        const auto [pnode, pspec] = lookup_sg_func(q.dag, q.candidate, f_idx);
        (void)pnode;
        if (pfp.root_host_idx == root_idx && pspec && pspec->placement == PlacementKind::ComputeAt) {
            total_l1 = saturating_add_u64(total_l1, pfp.active_l1_bytes);
        }
    }
    return total_l1;
}

uint64_t compute_unrolled_y_eval_rows(const FuncNode &node, const FuncScheduleSpec &spec, uint64_t tile_y) {
    const StageScheduleSpec *st0 = find_stage_spec(spec, 0);
    if (!st0 || node.root_bounds.size() < 2) {
        return 1ULL;
    }
    const SimulatedStage sim = simulate_stage_loops(node, nullptr, *st0);
    for (const SimulatedLoop &sl : sim.inner_to_outer) {
        if (sl.annotation == LoopAnnotation::Unroll && !sl.is_rvar && sl.origin_dim == 1) {
            return (std::min)(tile_y, kMaxL1EvalUnrolledRows);
        }
    }
    return 1ULL;
}

uint64_t estimate_cpu_root_l1_bytes(FuncId f_idx,
                                    const FuncNode &node,
                                    const FuncScheduleSpec &spec,
                                    const PerFuncFootprint &fp,
                                    const SubgraphQueryCtx &q,
                                    const HardwareProfile &hw,
                                    uint64_t *eval_tx_out = nullptr,
                                    uint64_t *eval_ty_out = nullptr,
                                    uint64_t *nat_lanes_out = nullptr) {
    const uint64_t eval_ty = compute_unrolled_y_eval_rows(node, spec, fp.tile_y);
    const uint64_t nat_lanes =
        static_cast<uint64_t>((std::max)(1, hw.simd.natural_lanes(primary_type(node))));
    const uint64_t eval_tx = (std::min)(fp.tile_x, nat_lanes * kL1EvalVectorsPerRow);
    if (eval_tx_out) *eval_tx_out = eval_tx;
    if (eval_ty_out) *eval_ty_out = eval_ty;
    if (nat_lanes_out) *nat_lanes_out = nat_lanes;
    return compute_root_inner_l1_bytes(f_idx, (std::max)(uint64_t{1}, eval_tx), eval_ty, q);
}

bool is_inner_dim0_subtile_attach(const ScheduleTree &candidate,
                                  const FuncGraphInfo &dag,
                                  const FuncScheduleSpec &spec,
                                  const PerFuncFootprint &fp) {
    if (spec.compute_at_var.empty() || spec.compute_at_var == "root" || spec.compute_at_var == "__root") {
        return false;
    }
    const FuncNode *anchor =
        !spec.compute_at_func.empty() ? dag.find_node(spec.compute_at_func) : dag.node_at(fp.root_host_idx);
    const FuncScheduleSpec *aspec = anchor ? candidate.spec_for(*anchor) : nullptr;
    if (!anchor || !aspec) {
        return false;
    }
    for (const StageScheduleSpec &hst : aspec->stages) {
        const SimulatedStage sim = simulate_stage_loops(*anchor, nullptr, hst);
        if (!sim.valid) {
            continue;
        }
        const auto it = std::find_if(sim.inner_to_outer.begin(), sim.inner_to_outer.end(),
                                     [&](const SimulatedLoop &sl) { return sl.var == spec.compute_at_var; });
        if (it == sim.inner_to_outer.end()) {
            continue;
        }
        const int d = it->origin_dim;
        if (it->is_rvar || it->annotation != LoopAnnotation::Serial || d < 0 ||
            static_cast<size_t>(d) >= anchor->root_bounds.size() ||
            anchor->root_bounds[static_cast<size_t>(d)].var == spec.compute_at_var) {
            return false;
        }
        if (d == 0) {
            return true;
        }
        return anchor->root_bounds.size() >= 3 && dim_extent_u64(*anchor, 0) <= 4ULL &&
               std::any_of(sim.inner_to_outer.begin(), sim.inner_to_outer.end(),
                           [d](const SimulatedLoop &sl) {
                               return sl.annotation == LoopAnnotation::Vectorize && sl.origin_dim == d;
                           });
    }
    return false;
}

struct KernelThreadDimMax {
    uint64_t dim[3] = {1ULL, 1ULL, 1ULL};
    bool has_threads = false;
    void observe(uint64_t tx, uint64_t ty, uint64_t tz) {
        has_threads = true;
        dim[0] = (std::max)(dim[0], (std::max)(uint64_t{1}, tx));
        dim[1] = (std::max)(dim[1], (std::max)(uint64_t{1}, ty));
        dim[2] = (std::max)(dim[2], (std::max)(uint64_t{1}, tz));
    }
};

int resolve_host_stage_for_var(const FuncScheduleSpec *host_spec, const std::string &at_var) {
    if (!host_spec || at_var.empty()) {
        return 0;
    }
    for (const StageScheduleSpec &st : host_spec->stages) {
        if (std::any_of(st.bindings.begin(), st.bindings.end(),
                        [&](const LoopBinding &b) { return b.var == at_var; }) ||
            std::any_of(st.splits.begin(), st.splits.end(),
                        [&](const SplitDirective &sp) {
                            return sp.outer_var == at_var || sp.inner_var == at_var || sp.old_var == at_var;
                        }) ||
            std::any_of(st.fuses.begin(), st.fuses.end(),
                        [&](const FuseDirective &fu) {
                            return fu.fused_var == at_var || fu.var1 == at_var || fu.var2 == at_var;
                        })) {
            return st.stage_index;
        }
    }
    return 0;
}

std::optional<CapacityViolation> check_gpu_func_threadgroup_cap(
    const FuncNode &node,
    const FuncScheduleSpec &spec,
    const PerFuncFootprint &fp,
    uint64_t max_threads,
    uint64_t max_threads_z,
    int host_kernel,
    int nested_host_stage,
    bool has_root_self_wrap,
    std::map<std::pair<int, int>, KernelThreadDimMax> &kernel_threads) {
    for (const StageScheduleSpec &st : spec.stages) {
        const size_t s = static_cast<size_t>((std::max)(0, st.stage_index));
        const StageLoopMetadata meta = compute_stage_loop_metadata(node, spec, s, true);
        auto var_extents = meta.est_extent;

        if (spec.placement == PlacementKind::ComputeAt && !fp.req_box.empty()) {
            std::unordered_map<std::string, uint64_t> box_extents;
            for (size_t d = 0; d < node.root_bounds.size() && d < fp.req_box.size(); ++d) {
                box_extents[node.root_bounds[d].var] =
                    static_cast<uint64_t>((std::max<int64_t>)(1, fp.req_box[d]));
            }
            for (const auto &sp : st.splits) {
                const auto it = (!sp.is_rvar && sp.factor > 0) ? box_extents.find(sp.old_var) : box_extents.end();
                if (it != box_extents.end()) {
                    const uint64_t parent = it->second;
                    const uint64_t f = static_cast<uint64_t>(sp.factor);
                    box_extents[sp.inner_var] =
                        (sp.tail == TailStrategy::GuardWithIf || sp.tail == TailStrategy::RoundUp ||
                         sp.tail == TailStrategy::ShiftInwards) ?
                            f :
                            (std::min)(parent, f);
                    box_extents[sp.outer_var] = ceil_div_u64(parent, f);
                }
            }
            for (const auto &fu : st.fuses) {
                const auto i1 = box_extents.find(fu.var1);
                const auto i2 = box_extents.find(fu.var2);
                if (i1 != box_extents.end() && i2 != box_extents.end()) {
                    box_extents[fu.fused_var] = saturating_mul_u64(i1->second, i2->second);
                }
            }
            for (const auto &[v, e] : box_extents) {
                var_extents[v] = e;
            }
        }

        uint64_t threads_product = 1ULL;
        uint64_t axis_exts[3] = {1ULL, 1ULL, 1ULL};
        size_t axis_idx = 0;
        bool has_thread_binding = false;
        for (const auto &b : st.bindings) {
            if (b.annotation != LoopAnnotation::GPUThread && b.annotation != LoopAnnotation::GPULane) {
                continue;
            }
            has_thread_binding = true;
            uint64_t ext = 1ULL;
            if (const auto it = var_extents.find(b.var); it != var_extents.end()) {
                ext = it->second;
            } else {
                const auto oit = meta.origin_dim.find(b.var);
                const std::string &odim = (oit != meta.origin_dim.end()) ? oit->second : std::string{};
                ext = (!node.root_bounds.empty() && odim == node.root_bounds[0].var)    ? fp.tile_x :
                      (node.root_bounds.size() >= 2 && odim == node.root_bounds[1].var) ? fp.tile_y :
                                                                                          1ULL;
            }
            const uint64_t safe_ext = (std::max)(uint64_t{1}, ext);
            if (axis_idx < 3) {
                axis_exts[axis_idx++] = safe_ext;
            }
            threads_product = saturating_mul_u64(threads_product, safe_ext);
        }
        if (has_thread_binding) {
            const int kstage = has_root_self_wrap                             ? 0 :
                               (spec.placement == PlacementKind::ComputeRoot) ? st.stage_index :
                                                                                nested_host_stage;
            kernel_threads[{host_kernel, kstage}].observe(axis_exts[0], axis_exts[1], axis_exts[2]);
            if (threads_product > max_threads || axis_exts[2] > max_threads_z) {
                std::ostringstream oss;
                oss << "Rule 1 (GPU threads): Func '" << node.name
                    << "' stage " << st.stage_index << " requires " << threads_product
                    << " threads/block > max_threads_per_threadgroup (" << max_threads << ")";
                const bool over_total = threads_product > max_threads;
                return CapacityViolation{
                    RejectKind::GpuThreads, static_cast<FuncId>(node.topo_index),
                    over_total ? threads_product : axis_exts[2],
                    over_total ? max_threads : max_threads_z, oss.str()};
            }
        }
    }
    return std::nullopt;
}

uint64_t gpu_shared_alloc_bytes_of(const FuncNode &node, const PerFuncFootprint &fp) {
    return fp.alloc_bytes > 0 ?
               fp.alloc_bytes :
               saturating_mul_u64(saturating_mul_u64(fp.req_tx, fp.req_ty),
                                  saturating_mul_u64(extra_dims_extent_u64(node), bytes_per_point_u64(node)));
}

std::optional<CapacityViolation> check_gpu_shared_working_set(const SubgraphQueryCtx &q,
                                                              const HardwareModel &hw_model,
                                                              const std::vector<FuncId> &group_sinks,
                                                              const TuningConfig &tuning) {
    const ScheduleTree &candidate = q.candidate;
    const FuncGraphInfo &dag = q.dag;
    const Subgraph &sg = q.sg;
    const SubgraphFootprintPlan &plan = q.plan;
    const HardwareProfile &hw = hw_model.raw_profile;
    const MemoryTierSpec *sh_tier = hw_model.memory.find_tier(MemoryTierId::GPUShared);
    const uint64_t shared_limit =
        (sh_tier && sh_tier->capacity_bytes > 0) ?
            sh_tier->capacity_bytes :
            (hw.gpu.threadgroup_memory_bytes > 0 ? hw.gpu.threadgroup_memory_bytes :
                                                   tuning.pruner.default_gpu_shared_bytes);
    const uint64_t max_threads = static_cast<uint64_t>(
        hw.gpu.max_threads_per_threadgroup > 0 ? hw.gpu.max_threads_per_threadgroup : kDefaultMaxThreadsPerThreadgroup);
    const uint64_t max_threads_z = static_cast<uint64_t>(
        hw.gpu.max_threadgroup_dim_z > 0 ? hw.gpu.max_threadgroup_dim_z : 64);

    const int max_k = (std::max)(0, static_cast<int>(dag.nodes.size()) - 1);
    SharedMemoryLivenessArena shared_arena;
    shared_arena.reset(static_cast<size_t>((std::max)(1, max_k + 1)), shared_limit);
    FuncBitSet touched_kernels(dag.nodes.size());
    std::map<std::pair<int, int>, KernelThreadDimMax> kernel_threads;
    auto clamp_k = [&](int k) { return std::clamp(k, 0, max_k); };
    auto block_step = [&](int c_idx, int k_idx) {
        return compute_gpu_shared_death_step(dag, candidate, k_idx, c_idx, {{c_idx, 0}});
    };

    for (int f_idx : sg.func_indices) {
        const auto [node_ptr, spec] = lookup_sg_func(dag, candidate, f_idx);
        if (!spec) {
            continue;
        }
        const FuncNode &node = *node_ptr;
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);
        const int host_kernel = clamp_k(fp.root_host_idx);
        const auto [host_node, host_spec] = lookup_sg_func(dag, candidate, host_kernel);
        (void)host_node;
        const int nested_stage = (spec->placement == PlacementKind::ComputeRoot) ?
                                     0 :
                                     resolve_host_stage_for_var(host_spec, spec->compute_at_var);
        const bool has_root_self_wrap =
            spec->placement == PlacementKind::ComputeRoot &&
            std::any_of(spec->stagings.begin(), spec->stagings.end(), [](const StagingSpec &vn) {
                return vn.kind == StagingKind::SelfWrapRoot && vn.anchor_func.empty();
            });

        if (spec->placement != PlacementKind::ComputeInline) {
            if (auto v = check_gpu_func_threadgroup_cap(
                    node, *spec, fp, max_threads, max_threads_z, host_kernel, nested_stage,
                    has_root_self_wrap, kernel_threads)) {
                return v;
            }
        }

        for (const StagingSpec &vn : spec->stagings) {
            if (vn.kind == StagingKind::SelfWrapRoot && vn.anchor_func.empty()) {
                if (vn.scatter_dim >= 1) {
                    kernel_threads[{host_kernel, 0}].observe(
                        static_cast<uint64_t>((std::max)(1, vn.scatter_x_tile)),
                        static_cast<uint64_t>((std::max)(8, vn.bx)), 1ULL);
                } else {
                    kernel_threads[{host_kernel, 0}].observe(
                        static_cast<uint64_t>((std::max)(16, vn.bx)), 1ULL, 1ULL);
                }
            }
            if (vn.kind == StagingKind::SelfWrapRoot && vn.memory_type == MemoryType::Tile &&
                vn.est_bytes > 0 && !vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
                if (const FuncNode *an = dag.find_node(vn.anchor_func)) {
                    const int ck = root_host_from_sinks(an->topo_index, group_sinks, candidate, dag);
                    const int ek = clamp_k(ck);
                    shared_arena.reserve(ek, f_idx, block_step(an->topo_index, ck), vn.est_bytes);
                    touched_kernels.set(ek);
                }
                continue;
            }
            if ((vn.kind == StagingKind::WrapEdge || vn.kind == StagingKind::SplitCone) &&
                vn.est_bytes > 0 &&
                (vn.memory_type == MemoryType::GPUShared || vn.memory_type == MemoryType::GPUSharedAsync)) {
                int ck = fp.root_host_idx;
                int birth = f_idx;
                int death = ck >= 0 ? ck : f_idx;
                if (const FuncNode *an = dag.find_node(vn.effective_anchor_func())) {
                    ck = root_host_from_sinks(an->topo_index, group_sinks, candidate, dag);
                    birth = (spec->placement == PlacementKind::ComputeInline ||
                             spec->placement == PlacementKind::ComputeRoot) ?
                                an->topo_index :
                                f_idx;
                    death = block_step(an->topo_index, ck);
                } else if (!vn.consumer_funcs.empty()) {
                    if (const FuncNode *cn = dag.find_node(vn.consumer_funcs[0])) {
                        ck = root_host_from_sinks(cn->topo_index, group_sinks, candidate, dag);
                        birth = death = block_step(cn->topo_index, ck);
                    }
                }
                const int ek = clamp_k(ck);
                shared_arena.reserve(ek, birth, death, vn.est_bytes);
                touched_kernels.set(ek);
                if (vn.bx > 0) {
                    const auto [kn, ks] = lookup_sg_func(dag, candidate, ek);
                    (void)kn;
                    const size_t n_dims = (std::max)({node.root_bounds.size(),
                                                      node.pure_args.size(),
                                                      static_cast<size_t>(node.func.has_pure_definition() ? node.func.dimensions() : 0)});
                    const uint64_t wx = static_cast<uint64_t>((std::max)(2, vn.bx));
                    const uint64_t wy = (n_dims >= 2 && vn.by >= 2) ?
                                            static_cast<uint64_t>(vn.by) :
                                            1ULL;
                    kernel_threads[{ek, resolve_host_stage_for_var(ks, vn.compute_at_var)}].observe(
                        wx, wy, 1ULL);
                }
            }
        }

        if (spec->memory_type == MemoryType::GPUShared && spec->placement != PlacementKind::ComputeInline) {
            const uint64_t shmem = gpu_shared_alloc_bytes_of(node, fp);
            const int death_step = compute_gpu_shared_death_step(
                dag, candidate, fp.root_host_idx, f_idx, collect_effective_read_sites(dag, candidate, f_idx));
            const int ek = clamp_k(fp.root_host_idx);
            shared_arena.reserve(ek, f_idx, death_step, shmem);
            touched_kernels.set(ek);
        }
    }

    for (const auto &[kernel_key, kmax] : kernel_threads) {
        if (!kmax.has_threads) {
            continue;
        }
        const uint64_t launch_threads =
            saturating_mul_u64(saturating_mul_u64(kmax.dim[0], kmax.dim[1]), kmax.dim[2]);
        if (launch_threads > max_threads || kmax.dim[2] > max_threads_z) {
            const FuncNode *kn = dag.node_at(kernel_key.first);
            std::ostringstream oss;
            oss << "Rule 1 (GPU threads): kernel '" << (kn ? kn->name : "subgraph")
                << "' stage " << kernel_key.second << " combined blockDim ("
                << kmax.dim[0] << "x" << kmax.dim[1] << "x" << kmax.dim[2]
                << " = " << launch_threads << ") > max_threads_per_threadgroup ("
                << max_threads << ")";
            const bool over_total = launch_threads > max_threads;
            return CapacityViolation{
                RejectKind::GpuThreads, kn ? static_cast<FuncId>(kernel_key.first) : kInvalidFuncId,
                over_total ? launch_threads : kmax.dim[2],
                over_total ? max_threads : max_threads_z, oss.str()};
        }
    }

    std::optional<CapacityViolation> sh_violation;
    touched_kernels.for_each([&](FuncId kernel_idx) -> bool {
        const uint64_t total_shared =
            (kernel_idx >= 0 && static_cast<size_t>(kernel_idx) < shared_arena.peak_per_root.size()) ?
                shared_arena.peak_per_root[static_cast<size_t>(kernel_idx)] :
                0ULL;
        if (total_shared > shared_limit) {
            const FuncNode *kn = dag.node_at(kernel_idx);
            std::ostringstream oss;
            oss << "Rule 1 (GPU shared memory): kernel '" << (kn ? kn->name : "subgraph")
                << "' uses " << total_shared << " B > threadgroup_memory_bytes ("
                << shared_limit << " B)";
            sh_violation = CapacityViolation{
                RejectKind::GpuSharedMemory, kn ? kernel_idx : kInvalidFuncId,
                total_shared, shared_limit, oss.str()};
            return false;
        }
        return true;
    });
    return sh_violation;
}

std::optional<CapacityViolation> check_cpu_l1_working_set(const SubgraphQueryCtx &q,
                                                          const HardwareModel &hw_model,
                                                          const CpuCacheBudgets &budgets,
                                                          const TuningConfig &tuning) {
    const HardwareProfile &hw = hw_model.raw_profile;
    for (int f_idx : q.sg.func_indices) {
        const auto [node_ptr, spec] = lookup_sg_func(q.dag, q.candidate, f_idx);
        if (!spec || spec->placement == PlacementKind::ComputeInline) {
            continue;
        }
        const FuncNode &node = *node_ptr;
        const PerFuncFootprint &fp = q.plan.by_func.at(f_idx);
        if (spec->placement == PlacementKind::ComputeAt ||
            spec->placement == PlacementKind::StoreAtComputeAt) {
            if (spec->placement == PlacementKind::ComputeAt &&
                is_inner_dim0_subtile_attach(q.candidate, q.dag, *spec, fp) &&
                fp.active_l1_bytes > budgets.l1d_budget) {
                std::ostringstream oss;
                oss << "Rule 1 (CPU L1D cap): inner ComputeAt tile for '" << node.name
                    << "' requires " << fp.active_l1_bytes << " B > " << std::fixed << std::setprecision(2)
                    << tuning.grammar.l1d_budget_fraction << " * L1D (" << budgets.l1d_budget << " B)";
                return CapacityViolation{
                    RejectKind::CpuL1Cap, static_cast<FuncId>(f_idx),
                    fp.active_l1_bytes, budgets.l1d_budget, oss.str()};
            }
            continue;
        }

        uint64_t eval_tx = 1ULL, eval_ty = 1ULL, nat_lanes = 1ULL;
        const uint64_t ws_l1 = estimate_cpu_root_l1_bytes(
            static_cast<FuncId>(f_idx), node, *spec, fp, q, hw, &eval_tx, &eval_ty, &nat_lanes);
        uint64_t effective_l1_limit = budgets.l1d_budget;
        if (eval_ty == 1) {
            const uint64_t min_tx = (std::min)(eval_tx, nat_lanes * uint64_t{2});
            const uint64_t min_row_ws = compute_root_inner_l1_bytes(
                static_cast<FuncId>(f_idx), (std::max)(uint64_t{1}, min_tx), uint64_t{1}, q);
            effective_l1_limit =
                (std::max)(budgets.l1d_budget, saturating_add_u64(min_row_ws, budgets.l1d_bytes / uint64_t{2}));
        }
        if (ws_l1 > effective_l1_limit) {
            std::ostringstream oss;
            oss << "Rule 1 (CPU L1D cap): root loop '" << node.name
                << "' tile (" << fp.tile_x << "x" << fp.tile_y << ") working set "
                << ws_l1 << " B > L1D budget (" << effective_l1_limit << " B)";
            return CapacityViolation{
                RejectKind::CpuL1Cap, static_cast<FuncId>(f_idx),
                ws_l1, effective_l1_limit, oss.str()};
        }
    }
    return std::nullopt;
}

struct SubgraphL2Accounting {
    std::map<int, uint64_t> nested_l2_per_root;
    std::map<int, uint64_t> nested_heap_per_root;
    uint64_t total_root_alloc_bytes = 0;
};

SubgraphL2Accounting accumulate_subgraph_l2_footprints(const SubgraphQueryCtx &q,
                                                       const std::vector<FuncId> &group_sinks,
                                                       bool is_gpu,
                                                       uint64_t stack_limit) {
    SubgraphL2Accounting acc;
    for (int f_idx : q.sg.func_indices) {
        const auto [node_ptr, spec] = lookup_sg_func(q.dag, q.candidate, f_idx);
        if (!spec) {
            continue;
        }
        const FuncNode &node = *node_ptr;
        const PerFuncFootprint &fp = q.plan.by_func.at(f_idx);

        if (!is_gpu) {
            for (const StagingSpec &vn : spec->stagings) {
                if ((vn.kind == StagingKind::SplitCone || vn.kind == StagingKind::WrapEdge) &&
                    vn.est_bytes > 0 && vn.memory_type != MemoryType::Register) {
                    int cons_host = fp.root_host_idx;
                    if (const FuncNode *an = q.dag.find_node(vn.effective_anchor_func())) {
                        cons_host = root_host_from_sinks(an->topo_index, group_sinks, q.candidate, q.dag);
                    }
                    if (cons_host >= 0) {
                        acc.nested_l2_per_root[cons_host] =
                            saturating_add_u64(acc.nested_l2_per_root[cons_host], vn.est_bytes);
                        if (vn.memory_type != MemoryType::Stack && vn.memory_type != MemoryType::GPUShared) {
                            acc.nested_heap_per_root[cons_host] =
                                saturating_add_u64(acc.nested_heap_per_root[cons_host], vn.est_bytes);
                        }
                    }
                }
            }
        }
        if (spec->placement == PlacementKind::ComputeInline) {
            continue;
        }
        if (spec->placement == PlacementKind::ComputeAt ||
            spec->placement == PlacementKind::StoreAtComputeAt) {
            if (!is_gpu || spec->memory_type != MemoryType::GPUShared) {
                acc.nested_l2_per_root[fp.root_host_idx] =
                    saturating_add_u64(acc.nested_l2_per_root[fp.root_host_idx], fp.alloc_bytes);
                const bool fits_on_stack =
                    !is_gpu && spec->memory_type == MemoryType::Stack && fp.alloc_bytes <= stack_limit;
                if (!fits_on_stack && spec->memory_type != MemoryType::Register &&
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
                acc.total_root_alloc_bytes = saturating_add_u64(
                    acc.total_root_alloc_bytes,
                    saturating_mul_u64(estimated_root_bytes_u64(node),
                                       static_cast<uint64_t>((std::max)(1, st.rfactor.factor))));
            }
        }
    }
    return acc;
}

std::optional<CapacityViolation> check_l2_and_memory_limit(const SubgraphQueryCtx &q,
                                                           const SubgraphL2Accounting &acc,
                                                           bool is_gpu,
                                                           const CpuCacheBudgets &budgets,
                                                           uint64_t memory_limit_bytes) {
    uint64_t max_concurrent_thread_heap_bytes = 0;
    std::map<int, uint64_t> budget_by_root;

    for (int f_idx : q.sg.func_indices) {
        const auto [node_ptr, spec] = lookup_sg_func(q.dag, q.candidate, f_idx);
        if (!spec || spec->placement != PlacementKind::ComputeRoot) {
            continue;
        }
        const FuncNode &node = *node_ptr;
        const PerFuncFootprint &fp = q.plan.by_func.at(f_idx);
        const auto nl2_it = acc.nested_l2_per_root.find(f_idx);
        const uint64_t nested_l2 = (nl2_it != acc.nested_l2_per_root.end()) ? nl2_it->second : 0ULL;
        const uint64_t par_trips = estimate_parallel_trips(node, *spec, fp.tile_x, fp.tile_y, is_gpu);
        const uint64_t root_l2_budget =
            (!is_gpu && par_trips <= budgets.p_cores) ? budgets.l2_budget_per_core :
                                                        budgets.l2_budget_per_thread;
        budget_by_root[f_idx] = root_l2_budget;

        if (!is_gpu && nested_l2 > root_l2_budget) {
            std::ostringstream oss;
            oss << "Rule 2 (Cluster L2 cap): per-thread tile/line buffers in '" << node.name
                << "' require " << nested_l2 << " B > L2 budget/thread ("
                << root_l2_budget << " B across " << budgets.n_shared_threads << " shared threads)";
            return CapacityViolation{
                RejectKind::L2Cap, static_cast<FuncId>(f_idx), nested_l2, root_l2_budget, oss.str()};
        }

        const uint64_t active_workers = is_gpu ? 1ULL : (std::min)(par_trips, budgets.eff_threads);
        const auto nh_it = acc.nested_heap_per_root.find(f_idx);
        const uint64_t nested_heap = (nh_it != acc.nested_heap_per_root.end()) ? nh_it->second : 0ULL;
        max_concurrent_thread_heap_bytes = (std::max)(max_concurrent_thread_heap_bytes, saturating_mul_u64(active_workers, nested_heap));
    }

    if (!is_gpu) {
        for (const auto &[host_idx, nested_l2] : acc.nested_l2_per_root) {
            const auto bit = budget_by_root.find(host_idx);
            const uint64_t host_budget =
                (bit != budget_by_root.end()) ? bit->second : budgets.l2_budget_per_thread;
            if (nested_l2 > host_budget) {
                std::ostringstream oss;
                oss << "Rule 2 (Cluster L2 cap): nested tile/line buffers require "
                    << nested_l2 << " B > L2 budget/thread (" << host_budget << " B)";
                return CapacityViolation{
                    RejectKind::L2Cap, q.dag.node_at(host_idx) ? static_cast<FuncId>(host_idx) : kInvalidFuncId,
                    nested_l2, host_budget, oss.str()};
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
            return CapacityViolation{
                RejectKind::MemoryLimit, kInvalidFuncId, peak_bytes, memory_limit_bytes, oss.str()};
        }
    }
    return std::nullopt;
}

int64_t sum_inlined_loads(const FuncNode &node,
                          const ScheduleTree &candidate,
                          const FuncGraphInfo &dag,
                          int depth = 0) {
    if (depth > kMaxInlineLoadDepth) {
        return 0;
    }
    int64_t extra_loads = 0;
    detail::for_each_direct_producer_id(dag, node, [&](FuncId pid) {
        const auto [pnode, pspec] = lookup_sg_func(dag, candidate, pid);
        if (pspec && pspec->placement == PlacementKind::ComputeInline) {
            for (const auto &pst : pnode->stages) {
                extra_loads += pst.ops.loads;
            }
            extra_loads += sum_inlined_loads(*pnode, candidate, dag, depth + 1);
        }
    });
    return extra_loads;
}

struct StageUnrollFactors {
    int spatial_unroll = 1;
    int channel_unroll = 1;
    int rvar_unroll = 1;
};

StageUnrollFactors compute_stage_unroll_factors(const FuncNode &node,
                                                const FuncScheduleSpec &spec,
                                                size_t s,
                                                const HardwareModel &hw_model,
                                                const TuningConfig &tuning) {
    StageUnrollFactors uf;
    uf.spatial_unroll = (s == 0) ? (std::max)(1, spec.unroll_factor) : 1;
    const StageScheduleSpec *st = find_stage_spec(spec, static_cast<int>(s));
    if (!st) {
        return uf;
    }
    const SimulatedStage sim = simulate_stage_loops(node, nullptr, *st);
    const int ssa_cap = max_live_ssa_unroll(
        node, static_cast<int>(s), hw_model, tuning.grammar.register_accum_utilization_cap);
    const uint64_t channel_dim_cap = static_cast<uint64_t>((std::max)(kMaxSharedLoadChannelUnroll, ssa_cap));

    int binding_spatial_prod = 1;
    for (const auto &b : st->bindings) {
        if (b.annotation != LoopAnnotation::Unroll) {
            continue;
        }
        const SimulatedLoop *sl = find_simulated_loop(sim, b.var);
        const int ext = sl ? static_cast<int>((std::min<int64_t>)((std::max<int64_t>)(1, sl->total_extent_est), kMaxUnrollProduct)) :
                             1;
        if (b.is_rvar) {
            uf.rvar_unroll = (std::min)(kMaxUnrollProduct, uf.rvar_unroll * (std::max)(1, ext));
            continue;
        }
        const int d = sl ? sl->origin_dim : -1;
        const uint64_t d_ext = (d >= 0) ? dim_extent_u64(node, static_cast<size_t>(d)) : 0ULL;
        const bool is_small_channel =
            ext <= kMaxSharedLoadChannelUnroll && d_ext == static_cast<uint64_t>(ext) &&
            ((d >= 2 && d_ext <= channel_dim_cap) ||
             (d == 0 && node.root_bounds.size() >= 3 &&
              d_ext <= static_cast<uint64_t>(kMaxSharedLoadChannelUnroll)));
        if (is_small_channel) {
            uf.channel_unroll = (std::max)(uf.channel_unroll, ext);
        } else {
            binding_spatial_prod = (std::min)(kMaxUnrollProduct, binding_spatial_prod * (std::max)(1, ext));
        }
    }
    uf.spatial_unroll = (std::max)(uf.spatial_unroll, binding_spatial_prod);
    return uf;
}

bool feeds_contraction_consumer(const FuncGraphInfo &dag,
                                const ScheduleTree &candidate,
                                const FuncNode &node,
                                size_t s,
                                const TuningConfig &tuning) {
    if (s != 0 || (!node.is_output && !node.is_structural_cut && node.consumers.size() != 1)) {
        return false;
    }
    if (node.stages.size() >= 2 && !node.stages.back().rvars.empty()) {
        return true;
    }
    const int max_hops = (std::max)(1, tuning.func_graph.max_contraction_epilogue_hops);
    std::vector<const FuncNode *> frontier = {&node};
    FuncBitSet seen(dag.nodes.size());
    seen.set(node.topo_index);
    for (int hop = 0; hop < max_hops && !frontier.empty(); ++hop) {
        std::vector<const FuncNode *> next_frontier;
        bool found = false;
        for (const FuncNode *cur : frontier) {
            detail::for_each_direct_producer_id(dag, *cur, [&](FuncId pid) {
                if (found || seen.test(pid)) {
                    return;
                }
                seen.set(pid);
                const auto [pn, ps] = lookup_sg_func(dag, candidate, pid);
                if (pn && pn->stages.size() >= 2 && !pn->stages.back().rvars.empty()) {
                    found = true;
                } else if (pn && pn->stages.size() == 1 && ps &&
                           ps->placement == PlacementKind::ComputeInline) {
                    next_frontier.push_back(pn);
                }
            });
            if (found) {
                return true;
            }
        }
        frontier = std::move(next_frontier);
    }
    return false;
}

std::optional<CapacityViolation> check_register_unroll_cap(const ScheduleTree &candidate,
                                                           const FuncGraphInfo &dag,
                                                           const Subgraph &sg,
                                                           const HardwareModel &hw_model,
                                                           bool is_gpu,
                                                           const TuningConfig &tuning) {
    const HardwareProfile &hw = hw_model.raw_profile;
    const int cpu_vec_regs = (std::max)(1, hw.simd.num_vector_registers);
    const int gpu_thread_regs = hw.gpu.max_registers_per_thread > 0 ?
                                    (std::min)(kMaxGpuThreadRegisters, hw.gpu.max_registers_per_thread) :
                                    kDefaultGpuThreadRegisters;
    const int available_regs = is_gpu ? (std::max)(cpu_vec_regs, gpu_thread_regs) : cpu_vec_regs;
    const int reg_budget = (std::max)(2, static_cast<int>(std::floor(tuning.pruner.register_total_utilization_cap *
                                                                     static_cast<double>(available_regs))));

    for (int f_idx : sg.func_indices) {
        const auto [node_ptr, spec] = lookup_sg_func(dag, candidate, f_idx);
        if (!spec || spec->placement == PlacementKind::ComputeInline) {
            continue;
        }
        const FuncNode &node = *node_ptr;
        const int tuple_elems = (std::max)(1, node.num_tuple_elements);
        const int64_t inlined_loads = sum_inlined_loads(node, candidate, dag);
        const size_t num_stages = (std::max)(size_t{1}, node.stages.size());

        for (size_t s = 0; s < num_stages; ++s) {
            const StageAnalysis *sa = find_stage_analysis(node, static_cast<int>(s));
            const bool is_assoc_fma =
                sa && !sa->rvars.empty() && !sa->has_scatter_store && !sa->has_sequential_self_dep;
            int base_ssa = (sa && sa->live_ssa_values > 0) ? sa->live_ssa_values : (tuple_elems + 2);
            if (s == 0 && inlined_loads > 0) {
                base_ssa += static_cast<int>((std::min)(inlined_loads, int64_t{4}));
            }
            const int live_vecs = std::clamp(base_ssa, 2, (std::min)(8, (std::max)(2, available_regs / 2)));
            const StageUnrollFactors uf = compute_stage_unroll_factors(node, *spec, s, hw_model, tuning);
            const int raw_max_unroll = (std::max)(1, static_cast<int>(std::floor(tuning.grammar.register_accum_utilization_cap *
                                                                                 static_cast<double>(available_regs) /
                                                                                 static_cast<double>(live_vecs))));
            const int ssa_unroll = max_live_ssa_unroll(
                node, static_cast<int>(s), hw_model, tuning.grammar.register_accum_utilization_cap);
            int max_unroll = (!is_gpu && inlined_loads == 0 && available_regs >= 8) ?
                                 (std::max)(ssa_unroll, raw_max_unroll) :
                                 raw_max_unroll;
            int total_live_regs = uf.spatial_unroll * live_vecs + (uf.channel_unroll - 1) * tuple_elems;
            int eff_reg_budget = reg_budget;

            if (is_assoc_fma || feeds_contraction_consumer(dag, candidate, node, s, tuning) ||
                (spec->memory_type == MemoryType::Register && spec->placement == PlacementKind::ComputeAt)) {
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
                const bool over_regs = total_live_regs > eff_reg_budget;
                return CapacityViolation{
                    RejectKind::RegisterUnroll, static_cast<FuncId>(node.topo_index),
                    static_cast<uint64_t>(over_regs ? total_live_regs : uf.spatial_unroll),
                    static_cast<uint64_t>(over_regs ? eff_reg_budget : max_unroll), oss.str()};
            }
            const int max_rvar_unroll = (std::max)(tuning.pruner.max_rvar_unroll, max_unroll * 4);
            if (uf.rvar_unroll > max_rvar_unroll) {
                std::ostringstream oss;
                oss << "Rule 4 (RDom unroll cap): Func '" << node.name
                    << "' stage " << s << " RVar unroll " << uf.rvar_unroll
                    << " > cap (" << max_rvar_unroll << ")";
                return CapacityViolation{
                    RejectKind::RDomUnroll, static_cast<FuncId>(node.topo_index),
                    static_cast<uint64_t>(uf.rvar_unroll), static_cast<uint64_t>(max_rvar_unroll), oss.str()};
            }
        }
    }
    return std::nullopt;
}

struct PlanePageSpec {
    uint64_t row_stride_bytes = 0;
    uint64_t active_rows = 1;
    uint64_t tile_span_bytes = 0;
    uint64_t active_planes = 1;
};

// Computes the exact active TLB page count across `ps.active_planes`:
//   Pages_plane = min(ceil((RowStrideBytes * ActiveRows) / page_size),
//                     ActiveRows * (ceil(TileSpanBytes / page_size) + 1))
uint64_t compute_plane_pages(const PlanePageSpec &ps, uint64_t page_size_bytes) {
    const uint64_t page_sz = (std::max)(uint64_t{1}, page_size_bytes);
    const uint64_t rows = (std::max)(uint64_t{1}, ps.active_rows);
    const uint64_t span_bytes = (std::max)(uint64_t{1}, ps.tile_span_bytes);
    const uint64_t stride_bytes = (std::max)(span_bytes, ps.row_stride_bytes);

    const uint64_t contiguous_bound = ceil_div_u64(saturating_mul_u64(stride_bytes, rows), page_sz);
    const uint64_t strided_bound = saturating_mul_u64(rows, saturating_add_u64(ceil_div_u64(span_bytes, page_sz), 1ULL));
    const uint64_t pages_per_plane = (std::min)(contiguous_bound, strided_bound);
    return saturating_mul_u64((std::max)(uint64_t{1}, ps.active_planes), pages_per_plane);
}

// Builds the stride, tile-span, active-row, and active-plane descriptor for `buf_node`
// when accessed over `(active_tx, active_ty)` inside `host_node`. Pure function.
PlanePageSpec build_buffer_plane_spec(const FuncNode &buf_node,
                                      const FuncScheduleSpec *buf_spec,
                                      uint64_t active_tx,
                                      uint64_t active_ty,
                                      uint64_t packed_stride_elems,
                                      const FuncNode &host_node,
                                      const FuncScheduleSpec &host_spec,
                                      bool host_has_reduction) {
    PlanePageSpec ps;
    const uint64_t w = packed_stride_elems > 0 ? packed_stride_elems : dim_extent_u64(buf_node, 0);
    const uint64_t h = dim_extent_u64(buf_node, 1);
    const uint64_t num_tuple = static_cast<uint64_t>((std::max)(1, buf_node.num_tuple_elements));
    const uint64_t bpp_per_tuple = (std::max)(uint64_t{1}, bytes_per_point_u64(buf_node) / num_tuple);

    bool interleaved = false;
    uint64_t interleaved_channels = 1ULL;
    uint64_t planar_channels = 1ULL;

    if (buf_node.root_bounds.size() >= 3) {
        const std::string &c_var = buf_node.root_bounds[2].var;
        const uint64_t c_ext = dim_extent_u64(buf_node, 2);
        if (buf_spec && !buf_spec->storage_order.empty() &&
            (buf_spec->storage_order[0] == c_var ||
             (buf_spec->storage_order.size() >= 2 && buf_spec->storage_order[1] == c_var))) {
            // Both pixel-interleaved `(c, x, y)` and row-interleaved `(x, c, y)` layouts keep
            // all `c_ext` channels of each row contiguous in one active plane (`y` stride = `w * c_ext`).
            interleaved = true;
            interleaved_channels = c_ext;
        } else {
            const std::string host_c_var =
                host_node.root_bounds.size() >= 3 ? host_node.root_bounds[2].var : "";
            if (!host_has_reduction && !host_c_var.empty() &&
                dim_extent_u64(host_node, 2) == c_ext &&
                is_channel_hoisted_outside_spatial_tile(host_node, host_spec, host_c_var)) {
                planar_channels = 1ULL;
            } else {
                planar_channels = c_ext;
            }
        }
        for (size_t d = 3; d < buf_node.root_bounds.size(); ++d) {
            planar_channels = saturating_mul_u64(planar_channels, dim_extent_u64(buf_node, d));
        }
    }

    const uint64_t pixel_stride_bytes =
        interleaved ? saturating_mul_u64(bpp_per_tuple, interleaved_channels) : bpp_per_tuple;
    ps.row_stride_bytes = saturating_mul_u64(w, pixel_stride_bytes);
    ps.tile_span_bytes = saturating_mul_u64((std::min)(w, (std::max)(uint64_t{1}, active_tx)),
                                            pixel_stride_bytes);
    ps.active_rows = (std::min)(h, (std::max)(uint64_t{1}, active_ty));
    ps.active_planes = saturating_mul_u64(num_tuple, planar_channels);
    return ps;
}

uint64_t compute_external_input_tlb_pages(const FuncNode &rnode,
                                          const FuncScheduleSpec &rspec,
                                          const FuncGraphInfo &dag,
                                          const Subgraph &sg,
                                          uint64_t eval_tx,
                                          uint64_t eval_ty,
                                          bool host_has_reduction,
                                          uint64_t ext_tile_bytes,
                                          const PlanePageSpec &out_ps,
                                          uint64_t page_size_bytes) {
    const bool has_any_wrapper = std::any_of(
        dag.nodes.begin(), dag.nodes.end(),
        [](const FuncNode &fn) { return fn.is_wrapper && fn.producers.empty(); });
    std::unordered_set<std::string> sg_wrapper_names;
    if (has_any_wrapper) {
        for (int fi : sg.func_indices) {
            if (const FuncNode *fn = dag.node_at(fi); fn && fn->is_wrapper && fn->producers.empty()) {
                sg_wrapper_names.insert(fn->name);
            }
        }
    }

    auto const_buf_ext = [](const auto &be, size_t d, uint64_t fallback) -> uint64_t {
        if (d < be.size()) {
            if (const auto ce = as_const_int(be[d].extent)) {
                return static_cast<uint64_t>((std::max)(int64_t{1}, *ce));
            }
        }
        return fallback;
    };

    uint64_t ext_pages = 0;
    bool added_inferred = false;
    for (const auto &arg : dag.inferred_args) {
        if (!arg.is_input() || !arg.is_buffer() ||
            (has_any_wrapper && !sg_wrapper_names.empty() &&
             sg_wrapper_names.count(arg.name) == 0 && sg_wrapper_names.count(arg.name + "_im") == 0)) {
            continue;
        }
        added_inferred = true;
        const auto &be = arg.argument_estimates.buffer_estimates;
        const uint64_t arg_w = const_buf_ext(be, 0, dim_extent_u64(rnode, 0));
        const uint64_t arg_h = const_buf_ext(be, 1, dim_extent_u64(rnode, 1));
        uint64_t arg_planes = 1ULL;
        if (!be.empty()) {
            for (size_t d = 2; d < be.size(); ++d) {
                arg_planes = saturating_mul_u64(arg_planes, const_buf_ext(be, d, 1ULL));
            }
        } else if (arg.dimensions >= 3) {
            arg_planes = extra_dims_extent_u64(rnode);
        }
        if (!host_has_reduction && rnode.root_bounds.size() >= 3 &&
            is_channel_hoisted_outside_spatial_tile(rnode, rspec, rnode.root_bounds[2].var) &&
            arg_planes == dim_extent_u64(rnode, 2)) {
            arg_planes = 1ULL;
        }
        const uint64_t elem_b = static_cast<uint64_t>((std::max)(1, arg.type.bytes()));
        ext_pages = saturating_add_u64(
            ext_pages,
            compute_plane_pages({saturating_mul_u64(arg_w, elem_b),
                                 (std::min)(arg_h, eval_ty),
                                 saturating_mul_u64((std::min)(arg_w, eval_tx), elem_b),
                                 arg_planes},
                                page_size_bytes));
    }
    if (!added_inferred && ext_tile_bytes > 0) {
        ext_pages = saturating_add_u64(ext_pages, compute_plane_pages(out_ps, page_size_bytes));
    }
    return ext_pages;
}

uint64_t compute_root_active_tlb_pages(FuncId root_idx,
                                       uint64_t eval_tx,
                                       uint64_t eval_ty,
                                       const SubgraphQueryCtx &q,
                                       uint64_t page_size_bytes) {
    const auto [rnode_ptr, rspec] = lookup_sg_func(q.dag, q.candidate, root_idx);
    if (!rspec) {
        return 1ULL;
    }
    const FuncNode &rnode = *rnode_ptr;
    const bool host_has_reduction = std::any_of(
        rnode.stages.begin(), rnode.stages.end(),
        [](const StageAnalysis &st) { return !st.rvars.empty(); });

    const PlanePageSpec out_ps =
        build_buffer_plane_spec(rnode, rspec, eval_tx, eval_ty, 0, rnode, *rspec, false);
    uint64_t active_pages = compute_plane_pages(out_ps, page_size_bytes);

    const RootReadCone cone = collect_root_read_cone(root_idx, eval_tx, eval_ty, q.candidate, q.dag);
    const FuncBitSet sg_mask = q.sg.member_mask();

    for (const auto &[p_idx, box] : cone.leaf_boxes) {
        const auto [pnode_ptr, pspec] = lookup_sg_func(q.dag, q.candidate, p_idx);
        if (!pnode_ptr) {
            continue;
        }
        const FuncNode &pnode = *pnode_ptr;
        const bool is_local_buf = sg_mask.test(p_idx) && pspec &&
                                  (pspec->placement == PlacementKind::ComputeAt ||
                                   pspec->placement == PlacementKind::StoreAtComputeAt);
        if (is_local_buf && q.plan.by_func.count(p_idx)) {
            const bool is_seq_scan = std::any_of(
                pnode.stages.begin(), pnode.stages.end(),
                [](const StageAnalysis &sa) { return sa.has_sequential_self_dep; });
            if (is_seq_scan) {
                const uint64_t tile_bytes = saturating_mul_u64(
                    saturating_mul_u64(box.first, box.second), bytes_per_point_u64(pnode));
                active_pages = saturating_add_u64(
                    active_pages, saturating_add_u64(ceil_div_u64(tile_bytes, page_size_bytes), uint64_t{2}));
            } else {
                active_pages = saturating_add_u64(
                    active_pages, ceil_div_u64(q.plan.by_func.at(p_idx).alloc_bytes, page_size_bytes));
            }
        } else {
            active_pages = saturating_add_u64(
                active_pages,
                compute_plane_pages(
                    build_buffer_plane_spec(pnode, pspec, box.first, box.second, 0, rnode, *rspec, host_has_reduction),
                    page_size_bytes));
        }
    }

    if (cone.leaf_boxes.empty()) {
        active_pages = saturating_add_u64(
            active_pages,
            compute_external_input_tlb_pages(
                rnode, *rspec, q.dag, q.sg, eval_tx, eval_ty, host_has_reduction,
                cone.ext_tile_bytes, out_ps, page_size_bytes));
    }
    return active_pages;
}

uint64_t estimate_func_tlb_pages(const FuncScheduleSpec &spec,
                                 FuncId f_idx,
                                 const SubgraphQueryCtx &q,
                                 uint64_t page_size_bytes) {
    const PerFuncFootprint &fp = q.plan.by_func.at(f_idx);
    if (spec.placement == PlacementKind::ComputeInline) {
        return 0;
    }
    if (spec.placement == PlacementKind::ComputeRoot) {
        return compute_root_active_tlb_pages(f_idx, fp.tile_x, fp.tile_y, q, page_size_bytes);
    }
    return (std::max)(uint64_t{1}, ceil_div_u64(fp.alloc_bytes, page_size_bytes));
}

CapacityViolation make_tlb_violation(FuncId f_idx,
                                     const FuncNode &node,
                                     uint64_t pages,
                                     uint64_t tlb_budget,
                                     const PrunerConfig &ptune) {
    std::ostringstream oss;
    oss << "Rule 3 (TLB thrashing guard): Func '" << node.name
        << "' touches " << pages << " active pages > " << std::fixed << std::setprecision(2)
        << ptune.tlb_utilization_cap << " * tlb_entries (" << tlb_budget << " pages)";
    return CapacityViolation{RejectKind::TlbThrashing, f_idx, pages, tlb_budget, oss.str()};
}

std::optional<CapacityViolation> check_cpu_tlb_pages(const SubgraphQueryCtx &q,
                                                     const CpuCacheBudgets &budgets,
                                                     const PrunerConfig &ptune) {
    for (int f_idx : q.sg.func_indices) {
        const auto [node, spec] = lookup_sg_func(q.dag, q.candidate, f_idx);
        if (!spec || spec->placement != PlacementKind::ComputeRoot) {
            continue;
        }
        const PerFuncFootprint &fp = q.plan.by_func.at(f_idx);
        const uint64_t pages = compute_root_active_tlb_pages(
            static_cast<FuncId>(f_idx), fp.tile_x, fp.tile_y, q, budgets.page_size);
        if (pages > budgets.tlb_budget) {
            return make_tlb_violation(static_cast<FuncId>(f_idx), *node, pages, budgets.tlb_budget, ptune);
        }
    }
    return std::nullopt;
}

bool update_split_factor_for_dim(FuncScheduleSpec &spec,
                                 const FuncNode &node,
                                 size_t dim_index,
                                 int old_factor,
                                 int new_factor) {
    if (dim_index >= node.root_bounds.size() || new_factor < 1) {
        return false;
    }
    if (spec.stages.empty()) {
        return true;
    }
    const std::string &dim_var = node.root_bounds[dim_index].var;
    bool updated_any = false;
    bool had_matching_split = false;
    for (auto &st : spec.stages) {
        for (auto &sp : st.splits) {
            if (sp.is_rvar || sp.old_var != dim_var ||
                std::any_of(st.bindings.begin(), st.bindings.end(), [&](const LoopBinding &b) {
                    return b.annotation == LoopAnnotation::Vectorize && b.var == sp.inner_var;
                })) {
                continue;
            }
            had_matching_split = true;
            int min_legal = 1;
            for (const auto &child : st.splits) {
                if (child.old_var == sp.inner_var) {
                    min_legal = (std::max)(min_legal, child.factor);
                }
            }
            const int clamped = (std::max)(min_legal, new_factor);
            if ((sp.factor == old_factor || sp.factor > clamped) && clamped < sp.factor) {
                sp.factor = clamped;
                updated_any = true;
                break;
            }
        }
    }
    return !had_matching_split || updated_any;
}

int sync_stage0_split_factor(const FuncScheduleSpec &spec, const std::string &dim_var, int fallback) {
    if (!spec.stages.empty()) {
        for (const auto &sp : spec.stages[0].splits) {
            if (!sp.is_rvar && sp.old_var == dim_var) {
                return sp.factor;
            }
        }
    }
    return fallback;
}

bool try_hoist_planar_channel_loop(FuncScheduleSpec &spec, const FuncNode &node) {
    if (node.root_bounds.size() < 3 || spec.stages.empty()) {
        return false;
    }
    const std::string &c_var = node.root_bounds[2].var;
    const uint64_t c_ext = dim_extent_u64(node, 2);
    if (c_ext <= 1 || is_channel_hoisted_outside_spatial_tile(node, spec, c_var)) {
        return false;
    }

    bool changed = false;
    for (auto &st : spec.stages) {
        if (std::any_of(st.fuses.begin(), st.fuses.end(), [&](const FuseDirective &fu) {
                return fu.var1 == c_var || fu.var2 == c_var || fu.fused_var == c_var;
            })) {
            continue;
        }

        int full_split_idx = -1;
        bool complex_split = false;
        for (size_t si = 0; si < st.splits.size(); ++si) {
            const auto &sp = st.splits[si];
            if (sp.old_var == c_var || sp.outer_var == c_var || sp.inner_var == c_var) {
                if (sp.old_var == c_var && static_cast<uint64_t>(sp.factor) >= c_ext && full_split_idx < 0) {
                    full_split_idx = static_cast<int>(si);
                } else {
                    complex_split = true;
                    break;
                }
            }
        }
        if (complex_split) {
            continue;
        }

        if (full_split_idx >= 0) {
            const std::string co = st.splits[full_split_idx].outer_var;
            const std::string ci = st.splits[full_split_idx].inner_var;
            bool ref_elsewhere = std::any_of(st.fuses.begin(), st.fuses.end(), [&](const FuseDirective &fu) {
                return fu.var1 == co || fu.var2 == co || fu.var1 == ci || fu.var2 == ci;
            });
            for (size_t si = 0; !ref_elsewhere && si < st.splits.size(); ++si) {
                if (static_cast<int>(si) != full_split_idx &&
                    (st.splits[si].old_var == co || st.splits[si].old_var == ci)) {
                    ref_elsewhere = true;
                }
            }
            if (ref_elsewhere) {
                continue;
            }
            const bool co_was_parallel = std::any_of(st.bindings.begin(), st.bindings.end(), [&](const LoopBinding &b) {
                return b.var == co && b.annotation == LoopAnnotation::Parallel;
            });
            st.splits.erase(st.splits.begin() + full_split_idx);
            st.bindings.erase(std::remove_if(st.bindings.begin(), st.bindings.end(),
                                             [&](const LoopBinding &b) { return b.var == co || b.var == ci; }),
                              st.bindings.end());
            st.reorder_vars.erase(std::remove_if(st.reorder_vars.begin(), st.reorder_vars.end(),
                                                 [&](const std::string &v) { return v == co || v == ci; }),
                                  st.reorder_vars.end());
            if (co_was_parallel && !st.reorder_vars.empty() &&
                std::none_of(st.bindings.begin(), st.bindings.end(),
                             [](const LoopBinding &b) { return b.annotation == LoopAnnotation::Parallel; })) {
                st.bindings.push_back({st.reorder_vars.back(), LoopAnnotation::Parallel, false});
            }
            st.reorder_vars.push_back(c_var);
            changed = true;
            continue;
        }

        const auto it = std::find(st.reorder_vars.begin(), st.reorder_vars.end(), c_var);
        if (it != st.reorder_vars.end() && std::next(it) != st.reorder_vars.end()) {
            st.reorder_vars.erase(it);
            st.reorder_vars.push_back(c_var);
            changed = true;
        } else if (st.reorder_vars.empty()) {
            for (const auto &b : node.root_bounds) {
                if (b.var != c_var) {
                    st.reorder_vars.push_back(b.var);
                }
            }
            st.reorder_vars.push_back(c_var);
            changed = true;
        }
    }
    return changed;
}

bool try_inject_x_strip_split_for_tlb(FuncScheduleSpec &spec,
                                      const FuncNode &node,
                                      const ScheduleTree &candidate,
                                      int target_tx_elems) {
    if (node.root_bounds.empty() || target_tx_elems < 1 || !spec.compute_with_func.empty() ||
        std::any_of(candidate.funcs.begin(), candidate.funcs.end(), [&](const FuncScheduleSpec &o) { return o.compute_with_func == node.name; })) {
        return false;
    }
    const std::string &x_var = node.root_bounds[0].var;
    if (spec.tile_x > target_tx_elems &&
        update_split_factor_for_dim(spec, node, 0, spec.tile_x, target_tx_elems)) {
        spec.tile_x = sync_stage0_split_factor(spec, x_var, (std::max)(target_tx_elems, 2));
        return true;
    }
    if (spec.stages.empty()) {
        return false;
    }

    StageScheduleSpec &s0 = spec.stages[0];
    std::string vec_outer_var;
    int vec_factor = 1;
    for (const auto &sp : s0.splits) {
        if (!sp.is_rvar && sp.old_var == x_var) {
            vec_outer_var = sp.outer_var;
            vec_factor = (std::max)(1, sp.factor);
            break;
        }
    }
    const int outer_strip_factor = (std::max)(1, target_tx_elems / vec_factor);
    const std::string strip_o = vec_outer_var + "_tlb_o";
    const std::string strip_i = vec_outer_var + "_tlb_i";
    if (vec_outer_var.empty() || outer_strip_factor <= 1 ||
        static_cast<uint64_t>(target_tx_elems) >= dim_extent_u64(node, 0) ||
        std::any_of(s0.fuses.begin(), s0.fuses.end(), [&](const FuseDirective &fu) {
            return fu.var1 == vec_outer_var || fu.var2 == vec_outer_var;
        }) ||
        std::any_of(candidate.funcs.begin(), candidate.funcs.end(), [&](const FuncScheduleSpec &o) {
            return (o.compute_at_func == node.name && o.compute_at_var == vec_outer_var) ||
                   (o.store_at_func == node.name && o.store_at_var == vec_outer_var);
        }) ||
        std::any_of(s0.splits.begin(), s0.splits.end(), [&](const SplitDirective &sp) {
            return sp.outer_var == strip_o || sp.inner_var == strip_i;
        })) {
        return false;
    }

    s0.splits.push_back({vec_outer_var, strip_o, strip_i, outer_strip_factor,
                         s0.stage_index == 0 ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf, false});
    const auto rv_it = std::find(s0.reorder_vars.begin(), s0.reorder_vars.end(), vec_outer_var);
    if (rv_it != s0.reorder_vars.end()) {
        const size_t idx = static_cast<size_t>(std::distance(s0.reorder_vars.begin(), rv_it));
        s0.reorder_vars[idx] = strip_i;
        s0.reorder_vars.insert(s0.reorder_vars.begin() + static_cast<std::ptrdiff_t>(idx + 1), strip_o);
    }
    for (auto &b : s0.bindings) {
        if (b.var == vec_outer_var && b.annotation == LoopAnnotation::Parallel) {
            b.var = strip_o;
        }
    }
    spec.tile_x = vec_factor * outer_strip_factor;
    return true;
}

}  // namespace

bool exceeds_thread_fast_heap(uint64_t scratch_bytes, const HardwareModel &hw_model) {
    if (hw_model.caps.is_gpu) {
        return false;
    }
    return scratch_bytes > hw_model.memory.effective_budget(MemoryTierId::ThreadFastHeap, 16384ULL);
}

void annotate_subgraph_capacity_metrics(ScheduleTree &candidate,
                                        const FuncGraphInfo &dag,
                                        const Subgraph &sg,
                                        const SubgraphFootprintPlan &plan,
                                        const HardwareModel &hw_model,
                                        const TuningConfig &tuning) {
    const SubgraphQueryCtx q{candidate, dag, sg, plan};
    const bool is_gpu = candidate_uses_gpu(candidate, sg, dag, hw_model);
    const CpuCacheBudgets budgets = compute_cpu_cache_budgets(hw_model, is_gpu, tuning);
    const std::vector<FuncId> group_sinks = resolve_canonical_group_sinks(dag, candidate);
    const SubgraphL2Accounting acc =
        accumulate_subgraph_l2_footprints(q, group_sinks, is_gpu, budgets.stack_limit);

    for (int f_idx : sg.func_indices) {
        const auto [node_ptr, spec] = lookup_sg_func(dag, candidate, f_idx);
        if (!spec || !plan.by_func.count(f_idx)) {
            continue;
        }
        const FuncNode &node = *node_ptr;
        const FuncId fid = static_cast<FuncId>(f_idx);
        const PerFuncFootprint &fp = plan.by_func.at(f_idx);

        if (spec->placement == PlacementKind::ComputeInline) {
            spec->est_l1_bytes = 0;
            spec->est_l2_bytes = 0;
            spec->est_tlb_pages = 0;
            continue;
        }

        if (is_gpu && spec->memory_type == MemoryType::GPUShared) {
            spec->est_l1_bytes = gpu_shared_alloc_bytes_of(node, fp);
        } else if (spec->placement == PlacementKind::ComputeRoot) {
            spec->est_l1_bytes = is_gpu ?
                                     compute_root_inner_l1_bytes(fid, fp.tile_x, fp.tile_y, q) :
                                     estimate_cpu_root_l1_bytes(fid, node, *spec, fp, q, hw_model.raw_profile);
        } else {
            spec->est_l1_bytes = fp.active_l1_bytes;
        }

        if (spec->placement == PlacementKind::ComputeRoot) {
            const auto nl2_it = acc.nested_l2_per_root.find(f_idx);
            const uint64_t nested_l2 = (nl2_it != acc.nested_l2_per_root.end()) ? nl2_it->second : 0ULL;
            const uint64_t own_tile_bytes = saturating_mul_u64(
                saturating_mul_u64(saturating_mul_u64(fp.tile_x, fp.tile_y), extra_dims_extent_u64(node)),
                bytes_per_point_u64(node));
            spec->est_l2_bytes = saturating_add_u64(nested_l2, own_tile_bytes);
        } else {
            spec->est_l2_bytes = fp.alloc_bytes;
        }

        spec->est_tlb_pages = estimate_func_tlb_pages(*spec, fid, q, budgets.page_size);
    }
}

void demote_oversized_stack_allocations(ScheduleTree &candidate,
                                        const FuncGraphInfo &dag,
                                        const Subgraph &sg,
                                        const SubgraphFootprintPlan &plan,
                                        const HardwareModel &hw_model,
                                        const TuningConfig &tuning) {
    if (candidate_uses_gpu(candidate, sg, dag, hw_model)) {
        return;
    }
    const CpuCacheBudgets budgets = compute_cpu_cache_budgets(hw_model, false, tuning);
    for (int f_idx : sg.func_indices) {
        const auto [node, spec] = lookup_sg_func(dag, candidate, f_idx);
        (void)node;
        if (spec && plan.by_func.count(f_idx) &&
            (spec->placement == PlacementKind::ComputeAt ||
             spec->placement == PlacementKind::StoreAtComputeAt) &&
            spec->memory_type == MemoryType::Stack &&
            plan.by_func.at(f_idx).alloc_bytes > budgets.stack_limit) {
            spec->memory_type = MemoryType::Auto;
            spec->hoist_storage = true;
        }
    }
}

std::optional<CapacityViolation> check_subgraph_capacities(
    const ScheduleTree &candidate,
    const FuncGraphInfo &dag,
    const Subgraph &sg,
    const SubgraphFootprintPlan &plan,
    const HardwareModel &hw_model,
    uint64_t memory_limit_bytes,
    const TuningConfig &tuning) {
    const SubgraphQueryCtx q{candidate, dag, sg, plan};
    const bool is_gpu = candidate_uses_gpu(candidate, sg, dag, hw_model);
    const CpuCacheBudgets budgets = compute_cpu_cache_budgets(hw_model, is_gpu, tuning);
    const std::vector<FuncId> group_sinks = resolve_canonical_group_sinks(dag, candidate);

    if (auto v = is_gpu ?
                     check_gpu_shared_working_set(q, hw_model, group_sinks, tuning) :
                     check_cpu_l1_working_set(q, hw_model, budgets, tuning)) {
        return v;
    }
    const SubgraphL2Accounting acc =
        accumulate_subgraph_l2_footprints(q, group_sinks, is_gpu, budgets.stack_limit);
    if (auto v = check_l2_and_memory_limit(q, acc, is_gpu, budgets, memory_limit_bytes)) {
        return v;
    }
    if (!is_gpu) {
        if (auto v = check_cpu_tlb_pages(q, budgets, tuning.pruner)) {
            return v;
        }
    }
    return check_register_unroll_cap(candidate, dag, sg, hw_model, is_gpu, tuning);
}

std::optional<CapacityViolation> try_repair_subgraph_tlb_pages(
    ScheduleTree &candidate,
    const FuncGraphInfo &dag,
    const Subgraph &sg,
    SubgraphFootprintPlan &plan,
    const TraceReport &trace,
    const HardwareModel &hw_model,
    bool *repaired_tlb,
    const PrunerConfig &ptune) {
    if (repaired_tlb != nullptr) {
        *repaired_tlb = false;
    }
    if (candidate_uses_gpu(candidate, sg, dag, hw_model)) {
        return std::nullopt;
    }

    const HardwareProfile &hw = hw_model.raw_profile;
    const uint64_t page_size = static_cast<uint64_t>(
        hw.cache_hierarchy.page_size_bytes > 0 ? hw.cache_hierarchy.page_size_bytes : kDefaultPageSizeBytes);
    const uint64_t tlb_entries = static_cast<uint64_t>(
        hw.cache_hierarchy.tlb_entries > 0 ? hw.cache_hierarchy.tlb_entries : kDefaultTlbEntries);
    const uint64_t tlb_budget = (std::max)(uint64_t{1},
                                           static_cast<uint64_t>(std::floor(ptune.tlb_utilization_cap * static_cast<double>(tlb_entries))));

    for (int f_idx : sg.func_indices) {
        const auto [node_ptr, spec] = lookup_sg_func(dag, candidate, f_idx);
        if (!spec) {
            continue;
        }
        const FuncNode &node = *node_ptr;
        const FuncId fid = static_cast<FuncId>(f_idx);
        uint64_t pages = estimate_func_tlb_pages(*spec, fid, SubgraphQueryCtx{candidate, dag, sg, plan}, page_size);
        spec->est_tlb_pages = pages;
        if (spec->placement != PlacementKind::ComputeRoot || pages <= tlb_budget) {
            continue;
        }

        bool mutated = false;
        auto refresh_after_mutation = [&]() {
            mutated = true;
            plan = compute_subgraph_footprints(candidate, dag, trace, sg, hw);
            const auto &ufp = plan.by_func.at(f_idx);
            pages = compute_root_active_tlb_pages(
                fid, ufp.tile_x, ufp.tile_y, SubgraphQueryCtx{candidate, dag, sg, plan}, page_size);
        };

        while (pages > tlb_budget && spec->tile_y > 1) {
            const int old_ty = spec->tile_y;
            const int next_ty = (std::max)(1, old_ty / 2);
            if (!update_split_factor_for_dim(*spec, node, 1, old_ty, next_ty)) {
                break;
            }
            spec->tile_y = (node.root_bounds.size() >= 2) ?
                               sync_stage0_split_factor(*spec, node.root_bounds[1].var, next_ty) :
                               next_ty;
            if (spec->tile_y == old_ty) {
                break;
            }
            refresh_after_mutation();
        }

        if (pages > tlb_budget && try_hoist_planar_channel_loop(*spec, node)) {
            refresh_after_mutation();
        }
        if (pages > tlb_budget) {
            const int nat_lanes = (std::max)(1, hw.simd.natural_lanes(primary_type(node)));
            const uint64_t elem_b = (std::max)(uint64_t{1},
                                               bytes_per_point_u64(node) / static_cast<uint64_t>((std::max)(1, node.num_tuple_elements)));
            const int page_elems = (std::max)(nat_lanes, static_cast<int>(page_size / elem_b));
            for (int div : {1, 2, 4}) {
                if (pages > tlb_budget &&
                    try_inject_x_strip_split_for_tlb(*spec, node, candidate, (std::max)(nat_lanes * 2, page_elems / div))) {
                    refresh_after_mutation();
                }
            }
        }

        spec->est_tlb_pages = pages;
        if (pages > tlb_budget) {
            CapacityViolation v = make_tlb_violation(fid, node, pages, tlb_budget, ptune);
            if (aslog::aslog_level() >= 2) {
                const auto &dbg_fp = plan.by_func.at(f_idx);
                const RootReadCone dbg_cone =
                    collect_root_read_cone(fid, dbg_fp.tile_x, dbg_fp.tile_y, candidate, dag);
                aslog(2) << "ProfileGuided [Pruner]: " << v.reason
                         << " (tx=" << dbg_fp.tile_x << ", ty=" << dbg_fp.tile_y
                         << ", leaves=" << dbg_cone.leaf_boxes.size() << ")\n";
                for (const auto &[lp, lb] : dbg_cone.leaf_boxes) {
                    const auto [lpn, lps] = lookup_sg_func(dag, candidate, lp);
                    const uint64_t alloc_b = plan.by_func.count(lp) ? plan.by_func.at(lp).alloc_bytes : 0ULL;
                    aslog(2) << "   leaf=" << (lpn ? lpn->name : "?")
                             << " box=" << lb.first << "x" << lb.second
                             << " place=" << (lps ? static_cast<int>(lps->placement) : -1)
                             << " alloc=" << alloc_b << "\n";
                }
            }
            return v;
        }
        if (mutated && repaired_tlb != nullptr) {
            *repaired_tlb = true;
        }
    }
    return std::nullopt;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
