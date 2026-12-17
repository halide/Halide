#include "search/Capacity.h"

#include "ASLog.h"
#include "analysis/Dataflow.h"
#include "schedule/Simulation.h"
#include "util/Format.h"
#include "util/SaturatingMath.h"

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
constexpr int kDefaultMaxThreadsPerThreadgroup = 1024;
constexpr int kDefaultGpuThreadRegisters = 32;

// Per-thread GPU registers the unroll cap assumes are usable, whatever the hardware maximum.
constexpr int kMaxGpuThreadRegisters = 96;

// Stack allocations are capped at a fraction of the thread stack, but never below a page.
constexpr uint64_t kMinStackLimitBytes = 4096;

// Builds a `HardwareModel` over `hw` and `tuning` for `is_gpu` capacity tier queries.
HardwareModel build_capacity_hw_model(const HardwareProfile &hw,
                                      bool is_gpu,
                                      const TuningConfig &tuning) {
    Target synth_target(Target::OSUnknown, Target::ArchUnknown, 64);
    if (is_gpu) {
        synth_target.set_feature(Target::CUDA);
    }
    return HardwareModel::from_profile(synth_target, hw, tuning);
}

// The CPU root-loop L1D check evaluates a sub-tile of 4 vectors per row and up to 8 unrolled rows.
constexpr uint64_t kL1EvalVectorsPerRow = 4;
constexpr uint64_t kMaxL1EvalUnrolledRows = 8;

// Inlined producer chains deeper than this contribute no extra loads.
constexpr int kMaxInlineLoadDepth = 8;

// Unroll products saturate here.
constexpr int kMaxUnrollProduct = 1024;

// Small channel loops (`pg_ci*`) of at most this extent share coordinate loads when unrolled.
constexpr int kMaxSharedLoadChannelUnroll = 4;

// Computes the simultaneously live extent across extra dimensions `d >= 2` inside the inner
// tile of `node`: small channel axes (`<= 4`) or inner-unrolled/vectorized axes stay live
// together, whereas large outer serial/parallel spatial or batch axes (`y=80`, `n=5`, `j=56`)
// contribute only their inner-unrolled factor (1 when not unrolled).
uint64_t active_inner_extra_extent_u64(const FuncNode &node, const FuncScheduleSpec *spec) {
    if (node.root_bounds.size() <= 2) {
        return 1ULL;
    }
    const StageScheduleSpec *st0 = (spec != nullptr) ? find_stage_spec(*spec, 0) : nullptr;
    uint64_t prod = 1ULL;
    for (size_t d = 2; d < node.root_bounds.size(); ++d) {
        const uint64_t ext = static_cast<uint64_t>((std::max<int64_t>)(1, node.root_bounds[d].extent_est));
        if (ext <= 4ULL) {
            prod = saturating_mul_u64(prod, ext);
            continue;
        }
        uint64_t live = 1ULL;
        if (st0 != nullptr) {
            const std::string &dvar = node.root_bounds[d].var;
            for (const LoopBinding &lb : st0->bindings) {
                if (lb.annotation != LoopAnnotation::Unroll &&
                    lb.annotation != LoopAnnotation::Vectorize) {
                    continue;
                }
                if (lb.var == dvar) {
                    live = ext;
                    break;
                }
                for (const SplitDirective &sp : st0->splits) {
                    if (sp.old_var == dvar && sp.inner_var == lb.var && sp.factor > 1) {
                        live = (std::min)(ext, static_cast<uint64_t>(sp.factor));
                        break;
                    }
                }
            }
        }
        prod = saturating_mul_u64(prod, live);
    }
    return prod;
}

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
    const FuncScheduleSpec *rspec = find_spec(candidate, rnode);
    const uint64_t out_extra = active_inner_extra_extent_u64(rnode, rspec);
    const uint64_t out_bytes = saturating_mul_u64(
        saturating_mul_u64(saturating_mul_u64(eval_tx, eval_ty), out_extra),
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
            const uint64_t p_extra = active_inner_extra_extent_u64(pnode, pspec);
            uint64_t p_bytes = saturating_mul_u64(
                saturating_mul_u64(saturating_mul_u64(box.first, box.second), p_extra),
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

// Verifies that every stage of non-inlined GPU Func `node` binds at most `max_threads`
// threads per threadgroup across `GPUThread` and `GPULane` loops, and updates per-kernel
// component-wise `(tx, ty, tz)` maximums for Halide's kernel launch `blockDim`.
// Each stage of a `ComputeRoot` Func launches its own GPU kernel `(host_idx, s)`, whereas nested
// `ComputeAt` stages share the kernel of the host stage that owns their `compute_at_var`.
int resolve_host_stage_for_var(const FuncScheduleSpec *host_spec, const std::string &at_var) {
    if (!host_spec || at_var.empty()) {
        return 0;
    }
    for (const StageScheduleSpec &st : host_spec->stages) {
        for (const auto &b : st.bindings) {
            if (b.var == at_var) {
                return st.stage_index;
            }
        }
        for (const auto &sp : st.splits) {
            if (sp.outer_var == at_var || sp.inner_var == at_var || sp.old_var == at_var) {
                return st.stage_index;
            }
        }
        for (const auto &fu : st.fuses) {
            if (fu.fused_var == at_var || fu.var1 == at_var || fu.var2 == at_var) {
                return st.stage_index;
            }
        }
    }
    return 0;
}

bool check_gpu_func_threadgroup_cap(const FuncNode &node,
                                    const FuncScheduleSpec &spec,
                                    const PerFuncFootprint &fp,
                                    uint64_t max_threads,
                                    uint64_t max_threads_z,
                                    int host_kernel,
                                    int nested_host_stage,
                                    bool has_root_self_wrap,
                                    std::map<std::pair<int, int>, KernelThreadDimMax> &kernel_threads,
                                    Rejection *rejection) {
    for (const StageScheduleSpec &st : spec.stages) {
        const size_t s = static_cast<size_t>((std::max)(0, st.stage_index));
        auto var_extents = compute_stage_var_extents(node, spec, s);
        // For nested `ComputeAt` stages, unsplit pure loop domains are bounded by `fp.req_box`,
        // whereas Halide's `split(..., factor, GuardWithIf)` always creates an inner loop of
        // static extent `factor` for `FuseGPUThreadLoops`.
        if (spec.placement == PlacementKind::ComputeAt && !fp.req_box.empty()) {
            std::unordered_map<std::string, uint64_t> box_extents;
            for (size_t d = 0; d < node.root_bounds.size() && d < fp.req_box.size(); ++d) {
                box_extents[node.root_bounds[d].var] =
                    static_cast<uint64_t>((std::max<int64_t>)(1, fp.req_box[d]));
            }
            for (const auto &sp : st.splits) {
                if (sp.is_rvar || sp.factor <= 0) {
                    continue;
                }
                const auto it = box_extents.find(sp.old_var);
                if (it == box_extents.end()) {
                    continue;
                }
                const uint64_t parent = it->second;
                const uint64_t f = static_cast<uint64_t>(sp.factor);
                box_extents[sp.inner_var] =
                    (sp.tail == TailStrategy::GuardWithIf || sp.tail == TailStrategy::RoundUp ||
                     sp.tail == TailStrategy::ShiftInwards) ?
                        f :
                        (std::min)(parent, f);
                box_extents[sp.outer_var] = ceil_div_u64(parent, f);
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
            const uint64_t safe_ext = (std::max)(uint64_t{1}, ext);
            if (axis_idx < 3) {
                axis_exts[axis_idx++] = safe_ext;
            }
            threads_product = saturating_mul_u64(threads_product, safe_ext);
        }
        if (has_thread_binding) {
            const int kstage =
                has_root_self_wrap                             ? 0 :
                (spec.placement == PlacementKind::ComputeRoot) ? st.stage_index :
                                                                 nested_host_stage;
            kernel_threads[{host_kernel, kstage}].observe(axis_exts[0], axis_exts[1], axis_exts[2]);
        }
        if (has_thread_binding && (threads_product > max_threads || axis_exts[2] > max_threads_z)) {
            std::ostringstream oss;
            oss << "Rule 1 (GPU threads): Func '" << node.name
                << "' stage " << st.stage_index << " requires " << threads_product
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
                                     const HardwareModel &hw_model,
                                     const TuningConfig &tuning,
                                     Rejection *rejection) {
    const MemoryTierSpec *sh_tier = hw_model.memory.find_tier(MemoryTierId::GPUShared);
    const uint64_t shared_limit =
        (sh_tier != nullptr && sh_tier->capacity_bytes > 0) ?
            sh_tier->capacity_bytes :
            tuning.pruner.default_gpu_shared_bytes;
    const uint64_t max_threads = static_cast<uint64_t>(
        hw.gpu.max_threads_per_threadgroup > 0 ? hw.gpu.max_threads_per_threadgroup : kDefaultMaxThreadsPerThreadgroup);
    const uint64_t max_threads_z = static_cast<uint64_t>(
        hw.gpu.max_threadgroup_dim_z > 0 ? hw.gpu.max_threadgroup_dim_z : 64);

    const int total_nodes = static_cast<int>(dag.nodes.size());
    SharedMemoryLivenessArena shared_arena;
    shared_arena.reset(static_cast<size_t>((std::max)(1, total_nodes)), shared_limit);
    std::set<int> touched_kernels;
    std::map<std::pair<int, int>, KernelThreadDimMax> kernel_threads;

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
        const int host_kernel = std::clamp(fp.root_host_idx, 0, (std::max)(0, total_nodes - 1));
        const FuncScheduleSpec *host_spec =
            (host_kernel >= 0 && static_cast<size_t>(host_kernel) < dag.nodes.size()) ?
                find_spec(candidate, dag.nodes[static_cast<size_t>(host_kernel)]) :
                nullptr;
        const int nested_host_stage =
            (spec->placement == PlacementKind::ComputeRoot) ?
                0 :
                resolve_host_stage_for_var(host_spec, spec->compute_at_var);
        const bool has_root_self_wrap =
            spec->placement == PlacementKind::ComputeRoot &&
            std::any_of(spec->stagings.begin(), spec->stagings.end(), [](const StagingSpec &vn) {
                return vn.kind == StagingKind::SelfWrapRoot && vn.anchor_func.empty();
            });

        if (spec->placement != PlacementKind::ComputeInline &&
            !check_gpu_func_threadgroup_cap(node, *spec, fp, max_threads, max_threads_z,
                                            host_kernel, nested_host_stage, has_root_self_wrap,
                                            kernel_threads, rejection)) {
            return false;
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
                    const int cons_kernel = resolve_root_host_index(an->topo_index, candidate, dag);
                    const int eff_kernel = std::clamp(cons_kernel, 0, (std::max)(0, total_nodes - 1));
                    shared_arena.reserve(eff_kernel, f_idx, block_step_in_kernel(an->topo_index, cons_kernel),
                                         vn.est_bytes);
                    touched_kernels.insert(eff_kernel);
                }
                continue;
            }
            if ((vn.kind == StagingKind::WrapEdge || vn.kind == StagingKind::SplitCone) &&
                vn.est_bytes > 0 &&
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
                if (vn.bx > 0) {
                    const FuncScheduleSpec *k_spec =
                        (eff_kernel >= 0 && static_cast<size_t>(eff_kernel) < dag.nodes.size()) ?
                            find_spec(candidate, dag.nodes[static_cast<size_t>(eff_kernel)]) :
                            nullptr;
                    const int wstage = resolve_host_stage_for_var(k_spec, vn.compute_at_var);
                    const uint64_t wy = (node.root_bounds.size() >= 2 && vn.by > 0) ?
                                            static_cast<uint64_t>(vn.by) :
                                            1ULL;
                    kernel_threads[{eff_kernel, wstage}].observe(static_cast<uint64_t>(vn.bx), wy, 1ULL);
                }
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

    for (const auto &[kernel_key, kmax] : kernel_threads) {
        if (!kmax.has_threads) {
            continue;
        }
        const int kernel_idx = kernel_key.first;
        const uint64_t launch_threads =
            saturating_mul_u64(saturating_mul_u64(kmax.dim[0], kmax.dim[1]), kmax.dim[2]);
        if (launch_threads > max_threads || kmax.dim[2] > max_threads_z) {
            const std::string kname =
                (kernel_idx >= 0 && static_cast<size_t>(kernel_idx) < dag.nodes.size()) ?
                    dag.nodes[kernel_idx].name :
                    "subgraph";
            std::ostringstream oss;
            oss << "Rule 1 (GPU threads): kernel '" << kname
                << "' stage " << kernel_key.second << " combined blockDim ("
                << kmax.dim[0] << "x" << kmax.dim[1] << "x" << kmax.dim[2]
                << " = " << launch_threads << ") > max_threads_per_threadgroup ("
                << max_threads << ")";
            *rejection = {RejectKind::GpuThreads, oss.str()};
            return false;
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
                                 const HardwareModel &hw_model,
                                 Rejection *rejection,
                                 const TuningConfig &tuning) {
    const MemoryTierSpec *l1_tier = hw_model.memory.find_tier(MemoryTierId::L1D);
    const uint64_t l1d_bytes =
        (l1_tier != nullptr && l1_tier->capacity_bytes > 0) ?
            l1_tier->capacity_bytes :
            tuning.pruner.default_l1d_bytes;
    const uint64_t l1d_budget = hw_model.memory.effective_budget(
        MemoryTierId::L1D,
        static_cast<uint64_t>(tuning.grammar.l1d_budget_fraction * static_cast<double>(l1d_bytes)));
    const uint64_t thread_stack = hw.core_topology.thread_stack_bytes > 0 ?
                                      hw.core_topology.thread_stack_bytes :
                                      tuning.pruner.default_thread_stack_bytes;
    const uint64_t stack_tier_budget = hw_model.memory.effective_budget(MemoryTierId::CPUStack);
    const uint64_t os_stack_limit = (std::max)({
        kMinStackLimitBytes,
        stack_tier_budget,
        static_cast<uint64_t>(tuning.grammar.stack_thread_fraction * static_cast<double>(thread_stack)),
    });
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

        if (!is_gpu) {
            for (const StagingSpec &vn : spec->stagings) {
                if ((vn.kind == StagingKind::SplitCone || vn.kind == StagingKind::WrapEdge) &&
                    vn.est_bytes > 0 && vn.memory_type != MemoryType::Register) {
                    int cons_host = fp.root_host_idx;
                    if (const FuncNode *an = dag.find_node(vn.effective_anchor_func())) {
                        cons_host = resolve_root_host_index(an->topo_index, candidate, dag);
                    }
                    if (cons_host >= 0) {
                        acc.nested_l2_per_root[cons_host] =
                            saturating_add_u64(acc.nested_l2_per_root[cons_host], vn.est_bytes);
                        if (vn.memory_type != MemoryType::Stack &&
                            vn.memory_type != MemoryType::GPUShared) {
                            acc.nested_heap_per_root[cons_host] =
                                saturating_add_u64(acc.nested_heap_per_root[cons_host], vn.est_bytes);
                        }
                    }
                }
            }
        }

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
    const StageScheduleSpec *st = find_stage_spec(spec, static_cast<int>(s));
    if (st == nullptr) {
        return uf;
    }

    const auto var_extents = compute_stage_var_extents(node, spec, s);
    int binding_spatial_prod = 1;
    for (const auto &b : st->bindings) {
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
                                     const ScheduleTree &candidate,
                                     const FuncNode &node,
                                     const FuncScheduleSpec &spec,
                                     size_t s,
                                     int tuple_elems,
                                     int64_t inlined_loads,
                                     int available_regs,
                                     const TuningConfig &tuning,
                                     Rejection *rejection) {
    const StageAnalysis *sa = find_stage_analysis(node, static_cast<int>(s));
    const bool is_assoc_fma_reduction =
        (sa != nullptr && !sa->rvars.empty() &&
         !sa->has_scatter_store && !sa->has_sequential_self_dep);
    const bool feeds_contraction_consumer = [&]() {
        if (s != 0 || (!node.is_output && !node.is_structural_cut && node.consumers.size() != 1)) {
            return false;
        }
        if (node.stages.size() >= 2 && !node.stages.back().rvars.empty()) {
            return true;
        }
        const int max_hops = (std::max)(1, tuning.func_graph.max_contraction_epilogue_hops);
        std::vector<const FuncNode *> frontier = {&node};
        std::set<int> seen = {node.topo_index};
        for (int hop = 0; hop < max_hops && !frontier.empty(); ++hop) {
            std::vector<const FuncNode *> next_frontier;
            for (const FuncNode *cur : frontier) {
                for (const std::string &pname : cur->producers) {
                    const FuncNode *pn = dag.find_node(pname);
                    if (!pn || !seen.insert(pn->topo_index).second) {
                        continue;
                    }
                    if (pn->stages.size() >= 2 && !pn->stages.back().rvars.empty()) {
                        return true;
                    }
                    const FuncScheduleSpec *ps = find_spec(candidate, *pn);
                    if (pn->stages.size() == 1 && ps && ps->placement == PlacementKind::ComputeInline) {
                        next_frontier.push_back(pn);
                    }
                }
            }
            frontier = std::move(next_frontier);
        }
        return false;
    }();

    int base_live_ssa = (sa != nullptr && sa->live_ssa_values > 0) ?
                            sa->live_ssa_values :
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

bool exceeds_thread_fast_heap(uint64_t scratch_bytes, const HardwareModel &hw_model) {
    if (hw_model.caps.is_gpu) {
        return false;
    }
    return scratch_bytes > hw_model.memory.effective_budget(MemoryTierId::ThreadFastHeap, 16384ULL);
}

bool evaluate_l1_and_gpu_shared(ScheduleTree &candidate,
                                const FuncGraphInfo &dag,
                                const Subgraph &sg,
                                const SubgraphFootprintPlan &plan,
                                const HardwareProfile &hw,
                                bool is_gpu,
                                Rejection *rejection,
                                const TuningConfig &tuning) {
    const HardwareModel hw_model = build_capacity_hw_model(hw, is_gpu, tuning);
    if (is_gpu) {
        return evaluate_gpu_shared_working_set(candidate, dag, sg, plan, hw, hw_model, tuning, rejection);
    }
    return evaluate_cpu_l1_working_set(candidate, dag, sg, plan, hw, hw_model, rejection, tuning);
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
    const HardwareModel hw_model = build_capacity_hw_model(hw, is_gpu, tuning);
    const int smt = (std::max)(1, hw.core_topology.smt_threads_per_core);
    const int cluster_cores = hw.cache_hierarchy.l2_shared_across_cluster ?
                                  (std::max)(1, hw.cache_hierarchy.cores_per_l2_cluster) :
                                  1;
    const uint64_t n_shared_threads = static_cast<uint64_t>(cluster_cores * smt);
    const uint64_t l2_capacity = hw.cache_hierarchy.l2_bytes_per_core > 0 ?
                                     hw.cache_hierarchy.l2_bytes_per_core :
                                     tuning.pruner.default_l2_bytes;
    const double effective_sharers =
        static_cast<double>(cluster_cores) * (smt > 1 ? tuning.grammar.l2_smt_sharer_factor : 1.0);
    const uint64_t fallback_l2_per_thread = static_cast<uint64_t>(
        (tuning.grammar.l2_budget_fraction * static_cast<double>(l2_capacity)) /
        (std::max)(1e-3, effective_sharers));
    const uint64_t l2_budget_per_thread = (std::max)(uint64_t{1},
                                                     is_gpu ? fallback_l2_per_thread :
                                                              hw_model.memory.effective_budget(MemoryTierId::L2, fallback_l2_per_thread));

    SubgraphL2Accounting acc = accumulate_subgraph_l2_footprints(candidate, dag, sg, plan, is_gpu);

    uint64_t max_concurrent_thread_heap_bytes = 0;
    const uint64_t eff_threads = static_cast<uint64_t>((std::max)(1, hw.core_topology.effective_threads()));

    const uint64_t p_cores = static_cast<uint64_t>((std::max)(1, hw.core_topology.performance_cores > 0 ?
                                                                     hw.core_topology.performance_cores :
                                                                     hw.core_topology.effective_threads()));
    const uint64_t l2_budget_per_core = (std::max)(uint64_t{1},
                                                   static_cast<uint64_t>((tuning.grammar.l2_budget_fraction * static_cast<double>(l2_capacity)) /
                                                                         static_cast<double>(cluster_cores)));
    std::map<int, uint64_t> budget_by_root;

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

        const uint64_t par_trips = estimate_parallel_trips(node, *spec, fp.tile_x, fp.tile_y, is_gpu);
        const uint64_t root_l2_budget =
            (!is_gpu && par_trips <= p_cores) ? l2_budget_per_core : l2_budget_per_thread;
        budget_by_root[f_idx] = root_l2_budget;

        if (!is_gpu && nested_l2 > root_l2_budget) {
            std::ostringstream oss;
            oss << "Rule 2 (Cluster L2 cap): per-thread tile/line buffers in '" << node.name
                << "' require " << nested_l2 << " B > L2 budget/thread ("
                << root_l2_budget << " B across " << n_shared_threads << " shared threads)";
            *rejection = {RejectKind::L2Cap, oss.str()};
            return false;
        }

        const uint64_t active_workers = is_gpu ? 1ULL : (std::min)(par_trips, eff_threads);
        const uint64_t root_thread_heap = saturating_mul_u64(active_workers, acc.nested_heap_per_root[f_idx]);
        max_concurrent_thread_heap_bytes = (std::max)(max_concurrent_thread_heap_bytes, root_thread_heap);
    }

    if (!is_gpu) {
        for (const auto &[host_idx, nested_l2] : acc.nested_l2_per_root) {
            const auto bit = budget_by_root.find(host_idx);
            const uint64_t host_budget = (bit != budget_by_root.end()) ? bit->second : l2_budget_per_thread;
            if (nested_l2 > host_budget) {
                std::ostringstream oss;
                oss << "Rule 2 (Cluster L2 cap): nested tile/line buffers require "
                    << nested_l2 << " B > L2 budget/thread (" << host_budget << " B)";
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
                    dag, candidate, node, *spec, s, tuple_elems, inlined_loads, available_regs, tuning, rejection)) {
                return false;
            }
        }
    }
    return true;
}

namespace {

// Fallback for a profile that leaves `tlb_entries` unset (<= 0).
constexpr int kDefaultTlbEntries = 1024;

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

// Estimates active TLB pages touched by external `ImageParam`/input buffers when `rnode`
// has no internal Func producers. Pure function.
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
    // Collect names of raw `ImageParam` wrappers that actually belong to `sg` so multi-subgraph
    // pipelines with hundreds of weight buffers only charge TLB pages for `sg`'s own inputs.
    std::unordered_set<std::string> sg_wrapper_names;
    bool has_any_wrapper_in_dag = false;
    for (const FuncNode &fn : dag.nodes) {
        if (fn.is_wrapper && fn.producers.empty()) {
            has_any_wrapper_in_dag = true;
            break;
        }
    }
    if (has_any_wrapper_in_dag) {
        for (int fi : sg.func_indices) {
            if (fi >= 0 && static_cast<size_t>(fi) < dag.nodes.size()) {
                const FuncNode &fn = dag.nodes[static_cast<size_t>(fi)];
                if (fn.is_wrapper && fn.producers.empty()) {
                    sg_wrapper_names.insert(fn.name);
                }
            }
        }
    }
    uint64_t ext_pages = 0;
    bool added_inferred = false;
    for (const auto &arg : dag.inferred_args) {
        if (!arg.is_input() || !arg.is_buffer()) {
            continue;
        }
        if (has_any_wrapper_in_dag && !sg_wrapper_names.empty() &&
            sg_wrapper_names.count(arg.name) == 0 &&
            sg_wrapper_names.count(arg.name + "_im") == 0) {
            continue;
        }
        added_inferred = true;
        uint64_t arg_w = dim_extent_u64(rnode, 0);
        uint64_t arg_h = dim_extent_u64(rnode, 1);
        uint64_t arg_planes = 1ULL;
        if (!arg.argument_estimates.buffer_estimates.empty()) {
            const auto &be = arg.argument_estimates.buffer_estimates;
            if (!be.empty()) {
                if (const auto ce = as_const_int(be[0].extent)) {
                    arg_w = static_cast<uint64_t>((std::max)(int64_t{1}, *ce));
                }
            }
            if (be.size() >= 2) {
                if (const auto ce = as_const_int(be[1].extent)) {
                    arg_h = static_cast<uint64_t>((std::max)(int64_t{1}, *ce));
                }
            }
            for (size_t d = 2; d < be.size(); ++d) {
                if (const auto ce = as_const_int(be[d].extent)) {
                    arg_planes = saturating_mul_u64(
                        arg_planes, static_cast<uint64_t>((std::max)(int64_t{1}, *ce)));
                }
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
        PlanePageSpec arg_ps;
        arg_ps.row_stride_bytes = saturating_mul_u64(arg_w, elem_b);
        arg_ps.tile_span_bytes = saturating_mul_u64((std::min)(arg_w, eval_tx), elem_b);
        arg_ps.active_rows = (std::min)(arg_h, eval_ty);
        arg_ps.active_planes = arg_planes;
        ext_pages = saturating_add_u64(ext_pages, compute_plane_pages(arg_ps, page_size_bytes));
    }

    if (!added_inferred && ext_tile_bytes > 0) {
        ext_pages = saturating_add_u64(ext_pages, compute_plane_pages(out_ps, page_size_bytes));
    }
    return ext_pages;
}

// Computes total active TLB pages touched per `(eval_tx, eval_ty)` tile of `ComputeRoot`
// Func `root_idx` across output planes, upstream Func buffers, and external input buffers.
uint64_t compute_root_active_tlb_pages(int root_idx,
                                       uint64_t eval_tx,
                                       uint64_t eval_ty,
                                       const ScheduleTree &candidate,
                                       const FuncGraphInfo &dag,
                                       const Subgraph &sg,
                                       const SubgraphFootprintPlan &plan,
                                       uint64_t page_size_bytes) {
    const FuncNode &rnode = dag.nodes[root_idx];
    const FuncScheduleSpec *rspec = find_spec(candidate, rnode);
    if (!rspec) {
        return 1ULL;
    }

    bool host_has_reduction = false;
    for (const auto &st : rnode.stages) {
        if (!st.rvars.empty()) {
            host_has_reduction = true;
            break;
        }
    }

    const PlanePageSpec out_ps = build_buffer_plane_spec(
        rnode, rspec, eval_tx, eval_ty, /*packed_stride_elems=*/0,
        rnode, *rspec, /*host_has_reduction=*/false);
    uint64_t active_pages = compute_plane_pages(out_ps, page_size_bytes);

    std::map<int, std::pair<uint64_t, uint64_t>> leaf_boxes;
    uint64_t ext_tile_bytes = 0;
    std::unordered_set<int> visited;
    collect_active_read_leaves(root_idx, eval_tx, eval_ty, candidate, dag,
                               &leaf_boxes, &ext_tile_bytes, &visited);

    const std::unordered_set<int> sg_set(sg.func_indices.begin(), sg.func_indices.end());
    for (const auto &[p_idx, box] : leaf_boxes) {
        const FuncNode &pnode = dag.nodes[p_idx];
        const FuncScheduleSpec *pspec = find_spec(candidate, pnode);
        const bool is_local_buf = sg_set.count(p_idx) && pspec &&
                                  (pspec->placement == PlacementKind::ComputeAt ||
                                   pspec->placement == PlacementKind::StoreAtComputeAt);
        if (is_local_buf && plan.by_func.count(p_idx)) {
            const PerFuncFootprint &pfp = plan.by_func.at(p_idx);
            const bool is_seq_scan = std::any_of(
                pnode.stages.begin(), pnode.stages.end(),
                [](const StageAnalysis &sa) { return sa.has_sequential_self_dep; });
            if (is_seq_scan) {
                const uint64_t tile_bytes = saturating_mul_u64(
                    saturating_mul_u64(box.first, box.second), bytes_per_point_u64(pnode));
                active_pages = saturating_add_u64(
                    active_pages,
                    saturating_add_u64(ceil_div_u64(tile_bytes, page_size_bytes), uint64_t{2}));
            } else {
                active_pages = saturating_add_u64(active_pages, ceil_div_u64(pfp.alloc_bytes, page_size_bytes));
            }
        } else {
            const PlanePageSpec in_ps = build_buffer_plane_spec(
                pnode, pspec, box.first, box.second, /*packed_stride_elems=*/0,
                rnode, *rspec, host_has_reduction);
            active_pages = saturating_add_u64(active_pages, compute_plane_pages(in_ps, page_size_bytes));
        }
    }

    if (leaf_boxes.empty()) {
        active_pages = saturating_add_u64(
            active_pages,
            compute_external_input_tlb_pages(
                rnode, *rspec, dag, sg, eval_tx, eval_ty, host_has_reduction,
                ext_tile_bytes, out_ps, page_size_bytes));
    }

    return active_pages;
}

// Sets and returns `est_tlb_pages` for Func `f_idx` (scheduled by `spec`) from `plan`: zero when
// inlined, the active pages of one `ComputeRoot` tile, or the pages of a nested Func's allocation.
uint64_t annotate_func_tlb_pages(FuncScheduleSpec &spec,
                                 int f_idx,
                                 const ScheduleTree &candidate,
                                 const FuncGraphInfo &dag,
                                 const Subgraph &sg,
                                 const SubgraphFootprintPlan &plan,
                                 uint64_t page_size_bytes) {
    const PerFuncFootprint &fp = plan.by_func.at(f_idx);
    if (spec.placement == PlacementKind::ComputeInline) {
        spec.est_tlb_pages = 0;
    } else if (spec.placement == PlacementKind::ComputeRoot) {
        spec.est_tlb_pages = compute_root_active_tlb_pages(
            f_idx, fp.tile_x, fp.tile_y, candidate, dag, sg, plan, page_size_bytes);
    } else {
        spec.est_tlb_pages = (std::max)(uint64_t{1}, ceil_div_u64(fp.alloc_bytes, page_size_bytes));
    }
    return spec.est_tlb_pages;
}

int min_child_split_factor(const StageScheduleSpec &st, const std::string &var_name) {
    int min_f = 1;
    for (const auto &sp : st.splits) {
        if (sp.old_var == var_name) {
            min_f = (std::max)(min_f, sp.factor);
        }
    }
    return min_f;
}

// Shrinks non-vectorized outer split factors on `dim_index` toward `new_factor`, respecting
// nested child split factors. Mutates `spec` in place; returns true if legal/updated.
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
        std::unordered_set<std::string> vec_vars;
        for (const auto &b : st.bindings) {
            if (b.annotation == LoopAnnotation::Vectorize) {
                vec_vars.insert(b.var);
            }
        }
        for (auto &sp : st.splits) {
            if (sp.is_rvar || sp.old_var != dim_var || vec_vars.count(sp.inner_var)) {
                continue;
            }
            had_matching_split = true;
            const int min_legal = (std::max)(1, min_child_split_factor(st, sp.inner_var));
            const int clamped_factor = (std::max)(min_legal, new_factor);
            if ((sp.factor == old_factor || sp.factor > clamped_factor) &&
                clamped_factor < sp.factor) {
                sp.factor = clamped_factor;
                updated_any = true;
                break;
            }
        }
    }
    return !had_matching_split || updated_any;
}

// Hoists a planar channel variable (`d == 2`) to outermost position in `reorder_vars` across
// stages of `spec` to cut active TLB planes per tile.
// Intent & outcome: When `Tiling` splits a small channel axis at full extent `(co, ci, c_ext)`
// for inner unrolling, the channel stays innermost and multiplies active TLB pages by `c_ext`.
// Lifting either an unsplit/unfused channel or a trivial full-extent channel split to the outermost
// loop reduces active planar TLB pages by `c_ext`x while preserving the spatial tile shape.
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
        // Check if `c_var` is fused or has a non-trivial partial split.
        bool fused = false;
        for (const auto &fu : st.fuses) {
            if (fu.var1 == c_var || fu.var2 == c_var || fu.fused_var == c_var) {
                fused = true;
                break;
            }
        }
        if (fused) {
            continue;
        }

        int full_split_idx = -1;
        bool complex_split = false;
        for (size_t si = 0; si < st.splits.size(); ++si) {
            const auto &sp = st.splits[si];
            if (sp.old_var == c_var || sp.outer_var == c_var || sp.inner_var == c_var) {
                if (sp.old_var == c_var && static_cast<uint64_t>(sp.factor) >= c_ext &&
                    full_split_idx < 0) {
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
            // Only rewrite when `co`/`ci` are not referenced by downstream splits/fuses.
            bool ref_elsewhere = false;
            for (size_t si = 0; si < st.splits.size(); ++si) {
                if (static_cast<int>(si) != full_split_idx &&
                    (st.splits[si].old_var == co || st.splits[si].old_var == ci)) {
                    ref_elsewhere = true;
                    break;
                }
            }
            for (const auto &fu : st.fuses) {
                if (fu.var1 == co || fu.var2 == co || fu.var1 == ci || fu.var2 == ci) {
                    ref_elsewhere = true;
                    break;
                }
            }
            if (ref_elsewhere) {
                continue;
            }
            bool co_was_parallel = false;
            for (const LoopBinding &b : st.bindings) {
                if (b.var == co && b.annotation == LoopAnnotation::Parallel) {
                    co_was_parallel = true;
                    break;
                }
            }
            st.splits.erase(st.splits.begin() + full_split_idx);
            st.bindings.erase(
                std::remove_if(st.bindings.begin(), st.bindings.end(),
                               [&](const LoopBinding &b) { return b.var == co || b.var == ci; }),
                st.bindings.end());
            st.reorder_vars.erase(
                std::remove_if(st.reorder_vars.begin(), st.reorder_vars.end(),
                               [&](const std::string &v) { return v == co || v == ci; }),
                st.reorder_vars.end());
            if (co_was_parallel && !st.reorder_vars.empty()) {
                const std::string &outer_spatial = st.reorder_vars.back();
                const bool has_par = std::any_of(
                    st.bindings.begin(), st.bindings.end(),
                    [](const LoopBinding &b) { return b.annotation == LoopAnnotation::Parallel; });
                if (!has_par) {
                    st.bindings.push_back({outer_spatial, LoopAnnotation::Parallel, false});
                }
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

// Attempts to narrow an existing X-tile split factor on `spec` down to `target_tx_elems`.
// Mutates `spec` in place; returns true if narrowed.
bool try_narrow_existing_x_tile(FuncScheduleSpec &spec,
                                const FuncNode &node,
                                int target_tx_elems) {
    if (spec.tile_x <= target_tx_elems) {
        return false;
    }
    const int old_tx = spec.tile_x;
    if (!update_split_factor_for_dim(spec, node, /*dim_index=*/0, old_tx, target_tx_elems)) {
        return false;
    }
    spec.tile_x = (std::max)(target_tx_elems, 2);
    if (!spec.stages.empty()) {
        const std::string &x_var = node.root_bounds[0].var;
        for (const auto &sp : spec.stages[0].splits) {
            if (!sp.is_rvar && sp.old_var == x_var) {
                spec.tile_x = sp.factor;
                break;
            }
        }
    }
    return true;
}

// Narrows `tile_x` or injects a safe outer X-strip split `(xo -> xo_tlb_o, xo_tlb_i)` on
// stage 0 so each strip spans at most `target_tx_elems`. Mutates `spec` in place.
bool try_inject_x_strip_split_for_tlb(FuncScheduleSpec &spec,
                                      const FuncNode &node,
                                      const ScheduleTree &candidate,
                                      int target_tx_elems) {
    if (node.root_bounds.empty() || target_tx_elems < 1 || !spec.compute_with_func.empty()) {
        return false;
    }
    for (const auto &other : candidate.funcs) {
        if (other.compute_with_func == node.name) {
            return false;
        }
    }
    if (try_narrow_existing_x_tile(spec, node, target_tx_elems)) {
        return true;
    }
    if (spec.stages.empty()) {
        return false;
    }

    const std::string &x_var = node.root_bounds[0].var;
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
    if (vec_outer_var.empty()) {
        return false;
    }

    const int outer_strip_factor = (std::max)(1, target_tx_elems / vec_factor);
    if (outer_strip_factor <= 1 ||
        static_cast<uint64_t>(target_tx_elems) >= dim_extent_u64(node, 0)) {
        return false;
    }

    for (const auto &fu : s0.fuses) {
        if (fu.var1 == vec_outer_var || fu.var2 == vec_outer_var) {
            return false;
        }
    }
    for (const auto &other : candidate.funcs) {
        if ((other.compute_at_func == node.name && other.compute_at_var == vec_outer_var) ||
            (other.store_at_func == node.name && other.store_at_var == vec_outer_var)) {
            return false;
        }
    }

    const std::string strip_o = vec_outer_var + "_tlb_o";
    const std::string strip_i = vec_outer_var + "_tlb_i";
    for (const auto &sp : s0.splits) {
        if (sp.outer_var == strip_o || sp.inner_var == strip_i) {
            return false;
        }
    }

    SplitDirective strip_split;
    strip_split.old_var = vec_outer_var;
    strip_split.outer_var = strip_o;
    strip_split.inner_var = strip_i;
    strip_split.factor = outer_strip_factor;
    strip_split.tail = s0.stage_index == 0 ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf;
    strip_split.is_rvar = false;
    s0.splits.push_back(strip_split);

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

// Iteratively halves `spec.tile_y` while `*pages > tlb_budget`, recomputing `plan` and `*pages`
// after each reduction. Mutates `spec`, `plan`, and `*pages`; returns true if mutated.
bool try_halve_y_tile_for_tlb(int f_idx,
                              FuncScheduleSpec &spec,
                              const FuncNode &node,
                              ScheduleTree &candidate,
                              const FuncGraphInfo &dag,
                              const TraceReport &trace,
                              const Subgraph &sg,
                              const HardwareProfile &hw,
                              uint64_t page_size,
                              uint64_t tlb_budget,
                              SubgraphFootprintPlan &plan,
                              uint64_t *pages) {
    bool mutated = false;
    while (*pages > tlb_budget && spec.tile_y > 1) {
        const int old_ty = spec.tile_y;
        const int next_ty = (std::max)(1, old_ty / 2);
        if (!update_split_factor_for_dim(spec, node, /*dim_index=*/1, old_ty, next_ty)) {
            break;
        }
        if (!spec.stages.empty() && node.root_bounds.size() >= 2) {
            const std::string &y_var = node.root_bounds[1].var;
            bool synced = false;
            for (const auto &sp : spec.stages[0].splits) {
                if (!sp.is_rvar && sp.old_var == y_var) {
                    spec.tile_y = sp.factor;
                    synced = true;
                    break;
                }
            }
            if (!synced) {
                spec.tile_y = next_ty;
            }
        } else {
            spec.tile_y = next_ty;
        }
        if (spec.tile_y == old_ty) {
            break;
        }
        mutated = true;
        plan = compute_subgraph_footprints(candidate, dag, trace, sg, hw);
        const auto &updated_fp = plan.by_func.at(f_idx);
        *pages = compute_root_active_tlb_pages(
            f_idx, updated_fp.tile_x, updated_fp.tile_y, candidate, dag, sg, plan, page_size);
    }
    return mutated;
}

}  // namespace

void annotate_subgraph_tlb_pages(ScheduleTree &candidate,
                                 const FuncGraphInfo &dag,
                                 const Subgraph &sg,
                                 const SubgraphFootprintPlan &plan,
                                 uint64_t page_size_bytes) {
    for (int f_idx : sg.func_indices) {
        if (FuncScheduleSpec *spec = find_spec(candidate, dag.nodes[f_idx])) {
            annotate_func_tlb_pages(*spec, f_idx, candidate, dag, sg, plan, page_size_bytes);
        }
    }
}

bool evaluate_and_repair_tlb_pages(ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
                                   const Subgraph &sg,
                                   SubgraphFootprintPlan &plan,
                                   const TraceReport &trace,
                                   const HardwareProfile &hw,
                                   bool is_gpu,
                                   bool *repaired_tlb,
                                   Rejection *rejection,
                                   const PrunerConfig &ptune) {
    const uint64_t page_size = static_cast<uint64_t>(
        hw.cache_hierarchy.page_size_bytes > 0 ? hw.cache_hierarchy.page_size_bytes : kDefaultPageSizeBytes);
    const uint64_t tlb_entries = static_cast<uint64_t>(
        hw.cache_hierarchy.tlb_entries > 0 ? hw.cache_hierarchy.tlb_entries : kDefaultTlbEntries);
    const uint64_t tlb_budget = (std::max)(uint64_t{1},
                                           static_cast<uint64_t>(std::floor(ptune.tlb_utilization_cap * static_cast<double>(tlb_entries))));

    // `est_tlb_pages` already matches `plan` (see `annotate_subgraph_tlb_pages`) until a repair
    // below changes the plan, after which each later Func is re-annotated.
    bool plan_changed = false;
    for (int f_idx : sg.func_indices) {
        const FuncNode &node = dag.nodes[f_idx];
        FuncScheduleSpec *spec = find_spec(candidate, node);
        if (!spec) {
            continue;
        }
        uint64_t pages = plan_changed ?
                             annotate_func_tlb_pages(*spec, f_idx, candidate, dag, sg, plan, page_size) :
                             spec->est_tlb_pages;
        if (spec->placement != PlacementKind::ComputeRoot || is_gpu || pages <= tlb_budget) {
            continue;
        }

        bool mutated = try_halve_y_tile_for_tlb(
            f_idx, *spec, node, candidate, dag, trace, sg, hw, page_size, tlb_budget, plan, &pages);

        if (pages > tlb_budget && try_hoist_planar_channel_loop(*spec, node)) {
            mutated = true;
            plan = compute_subgraph_footprints(candidate, dag, trace, sg, hw);
            const auto &updated_fp = plan.by_func.at(f_idx);
            pages = compute_root_active_tlb_pages(
                f_idx, updated_fp.tile_x, updated_fp.tile_y, candidate, dag, sg, plan, page_size);
        }

        if (pages > tlb_budget) {
            const int nat_lanes = (std::max)(1, hw.simd.natural_lanes(primary_type(node)));
            const uint64_t elem_b = (std::max)(uint64_t{1},
                                               bytes_per_point_u64(node) / static_cast<uint64_t>((std::max)(1, node.num_tuple_elements)));
            const int page_elems = (std::max)(nat_lanes, static_cast<int>(page_size / elem_b));
            // Progressively narrow X strip width (`page_elems`, `/2`, `/4`, min `2 * nat_lanes`)
            // when a single page-wide strip across deep multi-buffer pyramids still exceeds `tlb_budget`.
            for (int div : {1, 2, 4}) {
                if (pages <= tlb_budget) {
                    break;
                }
                const int target_tx = (std::max)(nat_lanes * 2, page_elems / div);
                if (try_inject_x_strip_split_for_tlb(*spec, node, candidate, target_tx)) {
                    mutated = true;
                    plan = compute_subgraph_footprints(candidate, dag, trace, sg, hw);
                    const auto &updated_fp = plan.by_func.at(f_idx);
                    pages = compute_root_active_tlb_pages(
                        f_idx, updated_fp.tile_x, updated_fp.tile_y, candidate, dag, sg, plan, page_size);
                }
            }
        }

        spec->est_tlb_pages = pages;
        plan_changed = plan_changed || mutated;
        if (pages > tlb_budget) {
            std::ostringstream oss;
            oss << "Rule 3 (TLB thrashing guard): Func '" << node.name
                << "' touches " << pages << " active pages > " << std::fixed << std::setprecision(2)
                << ptune.tlb_utilization_cap << " * tlb_entries (" << tlb_budget << " pages)";
            *rejection = {RejectKind::TlbThrashing, oss.str()};
            if (aslog::aslog_level() >= 2) {
                std::map<int, std::pair<uint64_t, uint64_t>> dbg_leaves;
                uint64_t dbg_ext = 0;
                std::unordered_set<int> dbg_vis;
                const auto &dbg_fp = plan.by_func.at(f_idx);
                collect_active_read_leaves(f_idx, dbg_fp.tile_x, dbg_fp.tile_y, candidate, dag,
                                           &dbg_leaves, &dbg_ext, &dbg_vis);
                aslog(2) << "ProfileGuided [Pruner]: " << rejection->reason
                         << " (tx=" << dbg_fp.tile_x << ", ty=" << dbg_fp.tile_y
                         << ", leaves=" << dbg_leaves.size() << ")\n";
                for (const auto &[lp, lb] : dbg_leaves) {
                    const FuncScheduleSpec *lps = find_spec(candidate, dag.nodes[lp]);
                    const uint64_t alloc_b = plan.by_func.count(lp) ? plan.by_func.at(lp).alloc_bytes : 0ULL;
                    aslog(2) << "   leaf=" << dag.nodes[lp].name
                             << " box=" << lb.first << "x" << lb.second
                             << " place=" << (lps ? static_cast<int>(lps->placement) : -1)
                             << " alloc=" << alloc_b << "\n";
                }
            }
            return false;
        }
        if (mutated) {
            *repaired_tlb = true;
        }
    }
    return true;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
