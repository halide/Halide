#include "schedule/RealizationTree.h"

#include "analysis/Dataflow.h"
#include "estimates/Estimates.h"
#include "search/FusionGroups.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr FuncId kUnresolvedGroupSink = -2;
constexpr FuncId kVisitingGroupSink = -3;
constexpr uint64_t kFallbackL1Budget = 24576;
constexpr uint64_t kFallbackL2Budget = 524288;
constexpr uint64_t kMaxAutoFoldRows = 256;
constexpr uint64_t kMaxRecomputedChannels = 4;

bool is_root_var_sentinel(const std::string &v) {
    return v == "root" || v == "__root";
}

bool is_gpu_loop_annotation(LoopAnnotation a) {
    return a == LoopAnnotation::GPUBlock || a == LoopAnnotation::GPUThread || a == LoopAnnotation::GPULane;
}

bool is_gpu_shared_mem_type(MemoryType mt) {
    return mt == MemoryType::GPUShared || mt == MemoryType::GPUSharedAsync;
}

bool edge_matches_producer(const EdgeFootprint &ef, const FuncNode &producer) {
    return (ef.producer_idx != kInvalidFuncId && producer.topo_index >= 0) ?
               (ef.producer_idx == producer.topo_index) :
               (ef.producer_name == producer.name);
}

bool parse_dollar_dim(const std::string &v, int *dim_out) {
    if (v.size() < 2 || v[0] != '$') return false;
    int val = 0;
    for (size_t i = 1; i < v.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(v[i]))) return false;
        val = val * 10 + (v[i] - '0');
        if (val > 30) return false;
    }
    *dim_out = val;
    return true;
}

template<typename Fn>
void for_each_ancestor_loop(const std::vector<LoopLevelNode> &loops, int start_lid, Fn &&fn) {
    int cur = start_lid;
    for (size_t guard = 0;
         cur >= 0 && static_cast<size_t>(cur) < loops.size() && guard < loops.size();
         ++guard) {
        const LoopLevelNode &parent_loop = loops[static_cast<size_t>(cur)];
        if (!fn(parent_loop)) break;
        cur = parent_loop.parent_loop_id;
    }
}

template<typename Fn>
void for_each_descendant_loop(const std::vector<LoopLevelNode> &loops, const LoopLevelNode &root, Fn &&fn) {
    std::vector<int> stack = root.child_loops;
    while (!stack.empty()) {
        const int cid = stack.back();
        stack.pop_back();
        if (cid < 0 || static_cast<size_t>(cid) >= loops.size()) continue;
        const LoopLevelNode &child = loops[static_cast<size_t>(cid)];
        if (fn(child)) stack.insert(stack.end(), child.child_loops.begin(), child.child_loops.end());
    }
}

int64_t inner_dim_extent_below_loop(const std::vector<LoopLevelNode> &loops,
                                    const LoopLevelNode &ln,
                                    int pure_dim) {
    if (ln.origin_dim == pure_dim) {
        return (std::max)(int64_t{1}, ln.step_extent);
    }
    int64_t inner_extent = 1;
    for_each_descendant_loop(loops, ln, [&](const LoopLevelNode &child) {
        if (!child.touches_pure_dim(pure_dim)) return true;
        if (child.origin_dim == pure_dim) {
            inner_extent = (std::max)(inner_extent,
                                      saturating_mul_i64((std::max)(int64_t{1}, child.step_extent),
                                                         (std::max)(int64_t{1}, child.trip_count_est)));
            return false;
        }
        inner_extent = saturating_mul_i64(inner_extent, (std::max)(int64_t{1}, child.trip_count_est));
        return true;
    });
    return inner_extent;
}

bool is_dim_tiled_at_loop_node(const std::vector<LoopLevelNode> &loops,
                               const LoopLevelNode &at_loop,
                               int pure_dim,
                               int64_t full_dim_extent) {
    if (pure_dim < 0 || pure_dim >= 32 || full_dim_extent <= 1) return false;
    bool tiled = false;
    for_each_ancestor_loop(loops, at_loop.loop_id, [&](const LoopLevelNode &parent_loop) {
        if (parent_loop.touches_pure_dim(pure_dim) &&
            inner_dim_extent_below_loop(loops, parent_loop, pure_dim) < full_dim_extent) {
            tiled = true;
            return false;
        }
        return true;
    });
    return tiled;
}

SimulatedStage simulate_lenient_stage_loops(const FuncNode &node,
                                            const TraceReport *trace,
                                            const StageScheduleSpec &st) {
    const FuncNode *eff_node = &node;
    FuncNode synth_node;
    if (node.stages.empty() && !node.func.get_contents().defined() && !node.root_bounds.empty()) {
        synth_node = node;
        StageAnalysis sa;
        sa.stage_index = st.stage_index;
        sa.pure_dims = node.root_bounds;
        synth_node.stages.push_back(std::move(sa));
        eff_node = &synth_node;
    }
    SimulatedStage sim = simulate_stage_loops(*eff_node, trace, st);
    if (sim.valid) return sim;

    StageScheduleSpec relaxed = st;
    for (SplitDirective &sp : relaxed.splits) {
        if (sp.tail == TailStrategy::RoundUp || sp.tail == TailStrategy::ShiftInwards) {
            sp.tail = TailStrategy::GuardWithIf;
        }
    }
    sim = simulate_stage_loops(*eff_node, trace, relaxed);
    if (sim.valid) return sim;

    relaxed.bindings.erase(
        std::remove_if(relaxed.bindings.begin(), relaxed.bindings.end(),
                       [](const LoopBinding &lb) {
                           return lb.annotation == LoopAnnotation::Vectorize ||
                                  lb.annotation == LoopAnnotation::Unroll;
                       }),
        relaxed.bindings.end());
    return simulate_stage_loops(*eff_node, trace, relaxed);
}

ExecutionScope classify_loop_exec_scope(LoopAnnotation ann, bool is_sme_streaming) {
    if (is_sme_streaming) return ExecutionScope::ClusterStreaming;
    switch (ann) {
    case LoopAnnotation::Parallel:
    case LoopAnnotation::GPUBlock:
        return ExecutionScope::BlockOrCore;
    case LoopAnnotation::GPULane:
        return ExecutionScope::WarpCooperative;
    case LoopAnnotation::Vectorize:
        return ExecutionScope::ThreadSIMD;
    case LoopAnnotation::GPUThread:
    case LoopAnnotation::Serial:
    case LoopAnnotation::Unroll:
        return ExecutionScope::Thread;
    }
    return ExecutionScope::Thread;
}

LoopRole classify_loop_role(const std::vector<LoopLevelNode> &all_loops,
                            const std::vector<int> &outer_to_inner_ids,
                            size_t pos,
                            bool stage_has_scan) {
    const LoopLevelNode &ln = all_loops[static_cast<size_t>(outer_to_inner_ids[pos])];
    switch (ln.annotation) {
    case LoopAnnotation::Parallel:
    case LoopAnnotation::GPUBlock:
        return LoopRole::GridOuter;
    case LoopAnnotation::GPUThread:
    case LoopAnnotation::GPULane:
        return LoopRole::SubgroupOrLane;
    case LoopAnnotation::Vectorize:
    case LoopAnnotation::Unroll:
        return LoopRole::VectorOrUnroll;
    case LoopAnnotation::Serial:
        break;
    }
    if (ln.is_rvar) {
        return (!stage_has_scan && ln.step_extent > 1) ? LoopRole::ReductionOuter : LoopRole::SerialScan;
    }
    const uint32_t mask = ln.origin_dim_mask;
    if (mask == 0u) return ln.step_extent > 1 ? LoopRole::TileOuter : LoopRole::SerialScan;

    bool outer_shares = false, inner_shares = false;
    uint32_t outer_other = 0u, inner_other = 0u;
    for (size_t i = 0; i < outer_to_inner_ids.size(); ++i) {
        if (i == pos) continue;
        const LoopLevelNode &o = all_loops[static_cast<size_t>(outer_to_inner_ids[i])];
        if (o.is_rvar) continue;
        if (i < pos) {
            outer_shares |= (o.origin_dim_mask & mask) != 0u;
            outer_other |= (o.origin_dim_mask & ~mask);
        } else {
            inner_shares |= (o.origin_dim_mask & mask) != 0u;
            inner_other |= (o.origin_dim_mask & ~mask);
        }
    }
    const bool is_split_or_fused = ln.step_extent > 1 || inner_shares || ((mask & (mask - 1u)) != 0u);
    if (outer_shares || (is_split_or_fused && (outer_other & ~inner_other) != 0u)) {
        return LoopRole::SubtileInner;
    }
    return is_split_or_fused ? LoopRole::TileOuter : LoopRole::SerialScan;
}

MemoryTierId resolve_memory_tier(MemoryType mem_type,
                                 bool at_root,
                                 bool uses_gpu,
                                 uint64_t alloc_bytes,
                                 uint64_t l1_budget,
                                 uint64_t l2_budget) {
    switch (mem_type) {
    case MemoryType::Register:
        return MemoryTierId::Register;
    case MemoryType::Tile:
        return MemoryTierId::TileRegister;
    case MemoryType::Stack:
        return MemoryTierId::CPUStack;
    case MemoryType::GPUShared:
        return MemoryTierId::GPUShared;
    case MemoryType::GPUSharedAsync:
        return MemoryTierId::GPUSharedAsync;
    case MemoryType::LockedCache:
    case MemoryType::VTCM:
        return MemoryTierId::L1D;
    case MemoryType::GPUTexture:
        return MemoryTierId::DRAM;
    case MemoryType::Heap:
    case MemoryType::Auto:
        break;
    }
    if (at_root || uses_gpu || alloc_bytes == 0) return MemoryTierId::DRAM;
    if (alloc_bytes <= l1_budget) return MemoryTierId::L1D;
    return (alloc_bytes <= l2_budget) ? MemoryTierId::L2 : MemoryTierId::DRAM;
}

int find_host_loop_id(const RealizationTree &rt,
                      const std::vector<std::vector<int>> &func_stage_instances,
                      FuncId host_func,
                      const std::string &var_name) {
    if (host_func < 0 || static_cast<size_t>(host_func) >= func_stage_instances.size() ||
        var_name.empty() || is_root_var_sentinel(var_name)) {
        return -1;
    }
    const auto &inst_ids = func_stage_instances[static_cast<size_t>(host_func)];
    for (int iid : inst_ids) {
        for (int lid : rt.instances[static_cast<size_t>(iid)].outer_to_inner_loops) {
            if (rt.loops[static_cast<size_t>(lid)].var_name == var_name) return lid;
        }
    }
    if (var_name == "__outermost") {
        for (int iid : inst_ids) {
            const auto &loops = rt.instances[static_cast<size_t>(iid)].outer_to_inner_loops;
            if (!loops.empty()) return loops.front();
        }
    }
    return -1;
}

ExecutionScope derive_attached_scope(const RealizationTree &rt,
                                     const std::vector<int> &loop_owner_instance,
                                     int attach_loop_id) {
    if (attach_loop_id < 0 || static_cast<size_t>(attach_loop_id) >= rt.loops.size()) {
        return ExecutionScope::Device;
    }
    std::vector<int> loop_chain;
    for_each_ancestor_loop(rt.loops, attach_loop_id, [&](const LoopLevelNode &parent_loop) {
        loop_chain.push_back(parent_loop.loop_id);
        return true;
    });
    std::reverse(loop_chain.begin(), loop_chain.end());

    const int owner_inst = loop_owner_instance[static_cast<size_t>(attach_loop_id)];
    ExecutionScope scope = (owner_inst >= 0 && static_cast<size_t>(owner_inst) < rt.instances.size()) ?
                               rt.instances[static_cast<size_t>(owner_inst)].active_scope :
                               ExecutionScope::Device;
    bool inside_gpu_block = false;
    for (int lid : loop_chain) {
        const LoopLevelNode &ln = rt.loops[static_cast<size_t>(lid)];
        if (ln.exec_scope == ExecutionScope::ClusterStreaming) {
            scope = ExecutionScope::ClusterStreaming;
        } else if (ln.annotation == LoopAnnotation::GPUBlock || ln.annotation == LoopAnnotation::Parallel) {
            inside_gpu_block |= (ln.annotation == LoopAnnotation::GPUBlock);
            scope = ExecutionScope::BlockOrCore;
        } else if (ln.annotation == LoopAnnotation::GPULane) {
            scope = ExecutionScope::WarpCooperative;
        } else if (ln.annotation == LoopAnnotation::GPUThread) {
            scope = ExecutionScope::Thread;
        } else if (ln.annotation == LoopAnnotation::Vectorize) {
            scope = ExecutionScope::ThreadSIMD;
        } else if (scope == ExecutionScope::Device || (scope == ExecutionScope::BlockOrCore && !inside_gpu_block)) {
            scope = ExecutionScope::Thread;
        }
    }
    return scope;
}

std::array<int, 3> compute_stage_gpu_threads(const SimulatedStage &sim,
                                             PlacementKind placement,
                                             const std::vector<int64_t> &compute_box) {
    std::array<int, 3> threads = {1, 1, 1};
    if (!sim.valid) return threads;
    size_t axis = 0;
    for (const SimulatedLoop &sl : sim.inner_to_outer) {
        if (sl.annotation != LoopAnnotation::GPUThread && sl.annotation != LoopAnnotation::GPULane) continue;
        int64_t ext = (std::max)(int64_t{1}, sl.total_extent_est);
        if (placement == PlacementKind::ComputeAt && !sl.is_rvar && !sl.constant_extent &&
            sl.origin_dim >= 0 && static_cast<size_t>(sl.origin_dim) < compute_box.size()) {
            ext = (std::min)(ext, (std::max)(int64_t{1}, compute_box[static_cast<size_t>(sl.origin_dim)]));
        }
        if (axis < 3) {
            threads[axis++] = static_cast<int>((std::min<int64_t>)(std::numeric_limits<int>::max(), (std::max)(int64_t{1}, ext)));
        }
    }
    return threads;
}

std::array<int, 3> compute_virtual_gpu_threads(const StagingSpec &vn, const FuncNode &pnode, bool is_root_virtual) {
    const auto box_threads = [&]() -> std::array<int, 3> {
        return {(std::max)(1, vn.bx), (pnode.root_bounds.size() >= 2 && vn.by > 0) ? vn.by : 1, 1};
    };
    switch (vn.kind) {
    case StagingKind::WrapEdge:
        return (vn.memory_type == MemoryType::Register && vn.stage_loads_in_registers) ?
                   std::array<int, 3>{1, 1, 1} :
                   box_threads();
    case StagingKind::SplitCone:
        return box_threads();
    case StagingKind::SelfWrapRoot:
        if (!is_root_virtual) return box_threads();
        return (vn.scatter_dim >= 1) ? std::array<int, 3>{(std::max)(1, vn.scatter_x_tile), (std::max)(8, vn.bx), 1} :
                                       std::array<int, 3>{(std::max)(16, vn.bx), 1, 1};
    case StagingKind::FactorReduction:
        if (is_root_virtual && vn.bx >= 2) return {std::clamp(vn.bx, 2, 32), 1, 1};
        if (!is_root_virtual && (vn.bx > 1 || vn.by > 1)) return {(std::max)(1, vn.bx), (std::max)(1, vn.by), 1};
        return {1, 1, 1};
    }
    return {1, 1, 1};
}

bool wrapper_stage_touches_gpu(const StageScheduleSpec &wst) {
    return std::any_of(wst.bindings.begin(), wst.bindings.end(),
                       [](const LoopBinding &lb) { return is_gpu_loop_annotation(lb.annotation); });
}

bool staging_touches_gpu_recursive(const StagingSpec &vn) {
    if (is_gpu_shared_mem_type(vn.memory_type)) return true;
    if (std::any_of(vn.wrapper_stages.begin(), vn.wrapper_stages.end(), wrapper_stage_touches_gpu)) {
        return true;
    }
    return std::any_of(vn.nested_stagings.begin(), vn.nested_stagings.end(), staging_touches_gpu_recursive);
}

std::array<int, 3> infer_wrapper_stage_gpu_threads(const StageScheduleSpec &wst,
                                                   const FuncNode &pnode,
                                                   const std::vector<int64_t> &compute_box) {
    struct WLoop {
        std::string var;
        int64_t extent = 1;
        LoopAnnotation ann = LoopAnnotation::Serial;
    };
    const std::vector<std::string> pargs = get_pure_storage_args(pnode);
    const size_t n_dims = (std::max)({pnode.root_bounds.size(), pargs.size(), compute_box.size()});
    std::vector<WLoop> loops;
    loops.reserve(n_dims + wst.splits.size() + 2);
    for (size_t d = 0; d < n_dims; ++d) {
        const int64_t ext = (d < compute_box.size() && compute_box[d] > 0) ?
                                compute_box[d] :
                                (d < pnode.root_bounds.size() ?
                                     (std::max)(int64_t{1}, pnode.root_bounds[d].extent_est) :
                                     int64_t{1});
        loops.push_back({"$" + std::to_string(d), ext, LoopAnnotation::Serial});
    }

    auto find_wloop = [&](const std::string &tok) -> int {
        if (tok.empty()) return -1;
        for (size_t i = 0; i < loops.size(); ++i) {
            if (loops[i].var == tok) return static_cast<int>(i);
        }
        int d = -1;
        if (!parse_dollar_dim(tok, &d)) {
            for (size_t k = 0; k < pnode.root_bounds.size(); ++k) {
                if (pnode.root_bounds[k].var == tok) {
                    d = static_cast<int>(k);
                    break;
                }
            }
            if (d < 0) {
                if (const auto it = std::find(pargs.begin(), pargs.end(), tok); it != pargs.end()) {
                    d = static_cast<int>(it - pargs.begin());
                }
            }
        }
        if (d >= 0) {
            const std::string dtok = "$" + std::to_string(d);
            for (size_t i = 0; i < loops.size(); ++i) {
                if (loops[i].var == dtok) return static_cast<int>(i);
            }
        }
        return -1;
    };

    std::vector<const SplitDirective *> normal_splits;
    for (const SplitDirective &sp : wst.splits) {
        if (!sp.old_var.empty() && sp.factor > 0 && !sp.outer_var.empty() && !sp.inner_var.empty() &&
            sp.outer_var != sp.inner_var) {
            normal_splits.push_back(&sp);
        }
    }

    auto apply_reorder = [&]() {
        if (wst.reorder_vars.size() < 2) return;
        std::vector<size_t> idx;
        for (const std::string &rv : wst.reorder_vars) {
            const int p = find_wloop(rv);
            if (p >= 0 && std::find(idx.begin(), idx.end(), static_cast<size_t>(p)) == idx.end()) {
                idx.push_back(static_cast<size_t>(p));
            }
        }
        if (idx.size() < 2) return;
        const std::vector<WLoop> old_loops = loops;
        std::vector<size_t> sorted = idx;
        std::sort(sorted.begin(), sorted.end());
        for (size_t k = 0; k < idx.size(); ++k) {
            loops[sorted[k]] = old_loops[idx[k]];
        }
    };

    size_t sp_i = 0, fu_i = 0;
    bool reordered = false;
    while (sp_i < normal_splits.size() || fu_i < wst.fuses.size()) {
        if (sp_i < normal_splits.size()) {
            const SplitDirective &sp = *normal_splits[sp_i];
            int p = find_wloop(sp.old_var);
            if (p < 0 && fu_i >= wst.fuses.size()) {
                p = static_cast<int>(loops.size());
                loops.push_back({sp.old_var, static_cast<int64_t>((std::max)(1, sp.factor)), LoopAnnotation::Serial});
            }
            if (p >= 0) {
                const int64_t parent_ext = (std::max)(int64_t{1}, loops[static_cast<size_t>(p)].extent);
                const int64_t f = (std::max)(int64_t{1}, effective_split_factor_est(sp, parent_ext));
                WLoop outer_l{sp.outer_var, (parent_ext + f - 1) / f, LoopAnnotation::Serial};
                loops[static_cast<size_t>(p)] = WLoop{sp.inner_var, f, LoopAnnotation::Serial};
                loops.insert(loops.begin() + p + 1, std::move(outer_l));
                ++sp_i;
                continue;
            }
        }
        if (fu_i < wst.fuses.size()) {
            if (!reordered && should_reorder_before_fuse(wst, [&](const std::string &v) { return find_wloop(v) >= 0; })) {
                apply_reorder();
                reordered = true;
            }
            const FuseDirective &fu = wst.fuses[fu_i++];
            int p1 = find_wloop(fu.var1), p2 = find_wloop(fu.var2);
            if (p1 >= 0 && p2 >= 0 && p1 != p2 && !fu.fused_var.empty()) {
                if (p2 != p1 + 1) {
                    WLoop copy2 = loops[static_cast<size_t>(p2)];
                    loops.erase(loops.begin() + p2);
                    p1 = find_wloop(fu.var1);
                    loops.insert(loops.begin() + p1 + 1, std::move(copy2));
                    p2 = p1 + 1;
                }
                loops[static_cast<size_t>(p1)].var = fu.fused_var;
                loops[static_cast<size_t>(p1)].extent =
                    saturating_mul_i64(loops[static_cast<size_t>(p1)].extent, loops[static_cast<size_t>(p2)].extent);
                loops.erase(loops.begin() + p2);
            }
            continue;
        }
        ++sp_i;
    }
    if (!reordered) apply_reorder();

    int gpu_thread_count = 0;
    for (const LoopBinding &lb : wst.bindings) {
        if (lb.annotation != LoopAnnotation::GPUThread && lb.annotation != LoopAnnotation::GPULane) continue;
        if (lb.annotation == LoopAnnotation::GPUThread && gpu_thread_count >= kMaxGpuLoopDims) continue;
        const int p = find_wloop(lb.var);
        if (p >= 0) {
            loops[static_cast<size_t>(p)].ann = lb.annotation;
            gpu_thread_count += (lb.annotation == LoopAnnotation::GPUThread);
        }
    }

    std::array<int, 3> threads = {1, 1, 1};
    size_t axis = 0;
    for (const WLoop &wl : loops) {
        if ((wl.ann == LoopAnnotation::GPUThread || wl.ann == LoopAnnotation::GPULane) && axis < 3) {
            threads[axis++] = static_cast<int>(
                (std::min<int64_t>)(std::numeric_limits<int>::max(), (std::max)(int64_t{1}, wl.extent)));
        }
    }
    return threads;
}

std::array<int, 3> infer_wrapper_stages_gpu_threads(const std::vector<StageScheduleSpec> &wrapper_stages,
                                                    const FuncNode &pnode,
                                                    const std::vector<int64_t> &compute_box) {
    if (wrapper_stages.empty()) return {1, 1, 1};
    std::array<int, 3> mx = infer_wrapper_stage_gpu_threads(wrapper_stages[0], pnode, compute_box);
    for (size_t i = 1; i < wrapper_stages.size(); ++i) {
        const auto cur = infer_wrapper_stage_gpu_threads(wrapper_stages[i], pnode, compute_box);
        for (size_t d = 0; d < 3; ++d) {
            mx[d] = (std::max)(mx[d], cur[d]);
        }
    }
    return mx;
}

StageInstanceKind to_stage_instance_kind(StagingKind kind) {
    switch (kind) {
    case StagingKind::WrapEdge:
        return StageInstanceKind::WrapEdge;
    case StagingKind::SelfWrapRoot:
        return StageInstanceKind::SelfWrapRoot;
    case StagingKind::SplitCone:
        return StageInstanceKind::SplitCone;
    case StagingKind::FactorReduction:
        return StageInstanceKind::FactorReduction;
    }
    return StageInstanceKind::WrapEdge;
}

bool func_spec_touches_gpu(const FuncScheduleSpec &spec) {
    if (is_gpu_shared_mem_type(spec.memory_type)) return true;
    for (const StageScheduleSpec &st : spec.stages) {
        if (std::any_of(st.bindings.begin(), st.bindings.end(),
                        [](const LoopBinding &lb) { return is_gpu_loop_annotation(lb.annotation); })) {
            return true;
        }
    }
    return std::any_of(spec.stagings.begin(), spec.stagings.end(), staging_touches_gpu_recursive);
}

std::vector<int64_t> default_node_box(const FuncNode &node) {
    std::vector<int64_t> box;
    box.reserve(node.root_bounds.size());
    for (const DimBound &db : node.root_bounds)
        box.push_back((std::max)(int64_t{1}, db.extent_est));
    return box;
}

bool staging_targets_consumer(const std::string &eff_anchor_name,
                              const std::vector<std::string> &eff_consumer_funcs,
                              const std::string &consumer_name,
                              FuncId group_sink,
                              const FuncGraphInfo &dag,
                              const std::vector<FuncId> &func_group_sink) {
    const FuncId anchor_id = dag.find_node_index(eff_anchor_name);
    const bool anchor_in_group =
        anchor_id != kInvalidFuncId && func_group_sink[static_cast<size_t>(anchor_id)] == group_sink;
    if (eff_consumer_funcs.empty()) return anchor_in_group;
    for (const std::string &cn : eff_consumer_funcs) {
        if (cn == consumer_name) return true;
        const FuncId cid = dag.find_node_index(cn);
        if (cid != kInvalidFuncId && func_group_sink[static_cast<size_t>(cid)] == kInlinedGroupSink && anchor_in_group) {
            return true;
        }
    }
    return false;
}

bool append_simulated_stage_loops(RealizationTree &rt,
                                  StageInstanceNode &sn,
                                  std::vector<int> *loop_owner_instance,
                                  FuncId fid,
                                  int stage_idx,
                                  const SimulatedStage &sim,
                                  const std::string &sme_var,
                                  bool stage_has_scan) {
    if (!sim.valid) return false;
    bool uses_gpu = false;
    int prev_lid = -1;
    for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
        const SimulatedLoop &sl = sim.inner_to_outer[static_cast<size_t>(k)];
        uses_gpu |= is_gpu_loop_annotation(sl.annotation);
        LoopLevelNode ln;
        ln.loop_id = static_cast<int>(rt.loops.size());
        ln.owner_func = fid;
        ln.stage_index = stage_idx;
        ln.var_name = sl.var;
        ln.annotation = sl.annotation;
        ln.exec_scope = classify_loop_exec_scope(sl.annotation, !sme_var.empty() && sl.var == sme_var);
        ln.is_rvar = sl.is_rvar;
        ln.constant_extent = sl.constant_extent;
        ln.origin_dim = sl.origin_dim;
        ln.origin_dim_mask = sl.origin_dim_mask;
        ln.origin_rvar = sl.origin_rvar;
        ln.step_extent = sl.step_extent;
        ln.trip_count_est = sl.total_extent_est;
        ln.parent_loop_id = prev_lid;

        if (prev_lid >= 0) rt.loops[static_cast<size_t>(prev_lid)].child_loops.push_back(ln.loop_id);
        sn.outer_to_inner_loops.push_back(ln.loop_id);
        if (loop_owner_instance) loop_owner_instance->push_back(sn.instance_id);
        prev_lid = ln.loop_id;
        rt.loops.push_back(std::move(ln));
    }
    for (size_t pos = 0; pos < sn.outer_to_inner_loops.size(); ++pos) {
        const int lid = sn.outer_to_inner_loops[pos];
        rt.loops[static_cast<size_t>(lid)].role =
            classify_loop_role(rt.loops, sn.outer_to_inner_loops, pos, stage_has_scan);
    }
    return uses_gpu;
}

struct PropagatedTileBox {
    uint64_t nx = 1;
    uint64_t ny = 1;
    std::vector<int64_t> full_box;
};

PropagatedTileBox propagate_tile_across_edge(const FuncGraphInfo &dag,
                                             uint64_t cons_tx,
                                             uint64_t cons_ty,
                                             const std::vector<int64_t> *cons_full_box,
                                             const std::map<std::string, int64_t> *fixed_rvar_extents,
                                             const FuncNode &cons_node,
                                             const FuncNode &prod_node,
                                             const EdgeSpanInfo &edge) {
    PropagatedTileBox out;
    const uint64_t w_p = dim_extent_u64(prod_node, 0);
    const uint64_t h_p = dim_extent_u64(prod_node, 1);
    out.full_box.resize(prod_node.root_bounds.size(), 1);
    for (size_t d = 0; d < prod_node.root_bounds.size(); ++d) {
        out.full_box[d] = (std::max)(int64_t{1}, prod_node.root_bounds[d].extent_est);
    }
    if (!cons_node.stages.empty() && !prod_node.root_bounds.empty()) {
        std::vector<int64_t> cons_box(cons_node.root_bounds.size(), 1);
        for (size_t d = 0; d < cons_node.root_bounds.size(); ++d) {
            cons_box[d] = (cons_full_box && d < cons_full_box->size() && (*cons_full_box)[d] > 0) ?
                              (*cons_full_box)[d] :
                              (std::max)(int64_t{1}, cons_node.root_bounds[d].extent_est);
        }
        if (!cons_box.empty()) {
            cons_box[0] = static_cast<int64_t>((std::min)(dim_extent_u64(cons_node, 0), (std::max)(uint64_t{1}, cons_tx)));
        }
        if (cons_box.size() >= 2) {
            cons_box[1] = static_cast<int64_t>((std::min)(dim_extent_u64(cons_node, 1), (std::max)(uint64_t{1}, cons_ty)));
        }
        bool direct_matched = false;
        std::vector<int64_t> p_box =
            compute_direct_producer_box_extents(dag, prod_node, cons_node, cons_box, fixed_rvar_extents, &direct_matched);
        if (!direct_matched) {
            p_box = compute_exact_producer_box_extents(dag, prod_node, cons_node, cons_box, fixed_rvar_extents);
        }
        out.nx = !p_box.empty() ? (std::min)(w_p, static_cast<uint64_t>((std::max)(int64_t{1}, p_box[0]))) : 1ULL;
        out.ny = p_box.size() >= 2 ? (std::min)(h_p, static_cast<uint64_t>((std::max)(int64_t{1}, p_box[1]))) : 1ULL;
        out.full_box = std::move(p_box);
        return out;
    }

    if (edge.has_gather) {
        out.nx = w_p;
        out.ny = h_p;
        return out;
    }
    uint64_t need_x = cons_tx, need_y = cons_ty;
    if (edge.is_downsample && edge.decim > 1) {
        need_x = saturating_mul_u64(cons_tx, edge.decim);
        need_y = saturating_mul_u64(cons_ty, edge.decim);
    } else if (edge.is_upsample && edge.decim > 1) {
        need_x = ceil_div_u64(cons_tx, edge.decim);
        need_y = ceil_div_u64(cons_ty, edge.decim);
    }
    out.nx = (std::max)(uint64_t{1}, (std::min)(w_p, saturating_add_u64(need_x, edge.span_x - 1)));
    out.ny = (std::max)(uint64_t{1}, (std::min)(h_p, saturating_add_u64(need_y, edge.span_y - 1)));
    if (!out.full_box.empty()) out.full_box[0] = static_cast<int64_t>(out.nx);
    if (out.full_box.size() >= 2) out.full_box[1] = static_cast<int64_t>(out.ny);
    return out;
}

struct ConsumerTileDemand {
    uint64_t req_tx = 1;
    uint64_t req_ty = 1;
    std::vector<int64_t> req_box;
    uint64_t max_span_y = 1;
    double inline_rho_sum = 1.0;
};

ConsumerTileDemand accumulate_consumer_tile_demands(const FuncNode &node,
                                                    const FuncScheduleSpec *prod_spec,
                                                    const PerFuncFootprint &fp,
                                                    const ScheduleTree &candidate,
                                                    const FuncGraphInfo &dag,
                                                    const FuncBitSet &sg_mask,
                                                    const SubgraphFootprintPlan &plan) {
    const uint64_t w = dim_extent_u64(node, 0), h = dim_extent_u64(node, 1);
    uint64_t max_need_x = 0, max_need_y = 0, max_span_y = 1;
    std::vector<int64_t> max_box(node.root_bounds.size(), 1);
    double inline_rho_sum = 0.0;
    int matched_consumers = 0;

    detail::for_each_direct_consumer_id(dag, node, [&](FuncId c_idx) {
        if (!sg_mask.test(c_idx)) return;
        const FuncNode *cons_ptr = dag.node_at(c_idx);
        const auto cfp_it = plan.by_func.find(c_idx);
        if (!cons_ptr || cfp_it == plan.by_func.end()) return;
        const FuncNode &cons_node = *cons_ptr;
        const FuncScheduleSpec *cons_spec = candidate.spec_for(cons_node);
        const PerFuncFootprint &cons_fp = cfp_it->second;
        const EdgeSpanInfo edge = summarize_edge(node, cons_node);

        std::map<std::string, int64_t> fixed_rv;
        if (cons_spec && prod_spec && prod_spec->placement == PlacementKind::ComputeAt &&
            prod_spec->compute_at_func == cons_node.name && !prod_spec->compute_at_var.empty()) {
            for (const StageScheduleSpec &cst : cons_spec->stages) {
                if (auto lfp = compute_loop_footprint(cons_node, nullptr, cst, prod_spec->compute_at_var)) {
                    fixed_rv = std::move(lfp->rvar_slices);
                    break;
                }
            }
        }

        max_span_y = (std::max)(max_span_y, edge.span_y);
        const PropagatedTileBox pbox = propagate_tile_across_edge(
            dag, cons_fp.req_tx > 0 ? cons_fp.req_tx : cons_fp.tile_x,
            cons_fp.req_ty > 0 ? cons_fp.req_ty : cons_fp.tile_y,
            cons_fp.req_box.empty() ? nullptr : &cons_fp.req_box,
            fixed_rv.empty() ? nullptr : &fixed_rv, cons_node, node, edge);
        max_need_x = (std::max)(max_need_x, pbox.nx);
        max_need_y = (std::max)(max_need_y, pbox.ny);
        for (size_t d = 0; d < max_box.size() && d < pbox.full_box.size(); ++d) {
            max_box[d] = (std::max)(max_box[d], pbox.full_box[d]);
        }

        double taps = 1.0;
        if (!edge.is_pointwise) {
            const double span_taps = edge.is_separable ?
                                         static_cast<double>(edge.span_x + edge.span_y - 1) :
                                         static_cast<double>(saturating_mul_u64(edge.span_x, edge.span_y));
            uint64_t max_rdom_pts = 1ULL;
            for (const EdgeFootprint &ef : cons_node.incoming_edges) {
                if (!edge_matches_producer(ef, node) || ef.consumer_stage < 0) continue;
                if (const StageAnalysis *cons_sa = find_stage_analysis(cons_node, ef.consumer_stage)) {
                    uint64_t rpts = 1ULL;
                    for (const DimBound &rv : cons_sa->rvars) {
                        rpts = saturating_mul_u64(rpts, static_cast<uint64_t>((std::max<int64_t>)(1, rv.extent_est)));
                    }
                    max_rdom_pts = (std::max)(max_rdom_pts, rpts);
                }
            }
            taps = (std::min)(span_taps, static_cast<double>(saturating_mul_u64((std::max)(uint64_t{1}, edge.call_site_count), max_rdom_pts)));
        }
        const double pts_ratio = static_cast<double>(estimated_root_points_u64(cons_node)) /
                                 static_cast<double>((std::max)(uint64_t{1}, estimated_root_points_u64(node)));
        const bool is_1tap_interleave =
            edge.call_site_count == 1 && edge.span_x <= 1 && edge.span_y <= 1 &&
            std::any_of(cons_node.incoming_edges.begin(), cons_node.incoming_edges.end(),
                        [&](const EdgeFootprint &ef) { return edge_matches_producer(ef, node) && ef.is_upsample; });
        const bool is_channel_mux_branch =
            edge.call_site_count == 1 && edge.span_x <= 1 && edge.span_y <= 1 &&
            node.root_bounds.size() == 2 && cons_node.root_bounds.size() == 3 &&
            (cons_node.producer_indices.size() >= 2 || cons_node.producers.size() >= 2) &&
            dim_extent_u64(cons_node, 0) == w && dim_extent_u64(cons_node, 1) == h;
        inline_rho_sum += cons_fp.recompute_rho * taps * ((is_1tap_interleave || is_channel_mux_branch) ? 1.0 : pts_ratio);
        ++matched_consumers;
    });

    if (matched_consumers == 0) {
        uint64_t host_tx = fp.tile_x, host_ty = fp.tile_y;
        if (const FuncNode *hnode = dag.node_at(fp.root_host_idx)) {
            if (const FuncScheduleSpec *hspec = candidate.spec_for(*hnode)) {
                const auto [htx, hty] = infer_tile_xy(*hnode, *hspec);
                host_tx = (std::max)(host_tx, htx);
                host_ty = (std::max)(host_ty, hty);
            }
        }
        max_need_x = (std::min)(w, host_tx);
        max_need_y = (std::min)(h, host_ty);
        for (size_t d = 0; d < max_box.size(); ++d) {
            max_box[d] = (std::max)(int64_t{1}, node.root_bounds[d].extent_est);
        }
        inline_rho_sum = 1.0;
    }

    ConsumerTileDemand demand;
    demand.req_tx = (std::max)(uint64_t{1}, (std::min)(w, max_need_x));
    demand.req_ty = (std::max)(uint64_t{1}, (std::min)(h, max_need_y));
    if (!max_box.empty()) max_box[0] = static_cast<int64_t>(demand.req_tx);
    if (max_box.size() >= 2) max_box[1] = static_cast<int64_t>(demand.req_ty);
    demand.req_box = std::move(max_box);
    demand.max_span_y = max_span_y;
    demand.inline_rho_sum = inline_rho_sum;
    return demand;
}

struct HostTileAnchor {
    FuncId id = kInvalidFuncId;
    const FuncNode *node = nullptr;
    const FuncScheduleSpec *spec = nullptr;
    const PerFuncFootprint *fp = nullptr;
    double rho = 1.0;
    uint64_t tx = 1;
    uint64_t ty = 1;
};

HostTileAnchor resolve_host_tile_anchor(const PerFuncFootprint &fp,
                                        const ScheduleTree &candidate,
                                        const FuncGraphInfo &dag,
                                        const SubgraphFootprintPlan &plan) {
    HostTileAnchor anchor{fp.root_host_idx, dag.node_at(fp.root_host_idx), nullptr, nullptr, 1.0, fp.tile_x, fp.tile_y};
    if (!anchor.node) return anchor;
    anchor.spec = candidate.spec_for(*anchor.node);
    if (const auto hit = plan.by_func.find(fp.root_host_idx); hit != plan.by_func.end()) {
        anchor.fp = &hit->second;
        anchor.rho = hit->second.recompute_rho;
        anchor.tx = hit->second.tile_x;
        anchor.ty = hit->second.tile_y;
    } else if (anchor.spec) {
        std::tie(anchor.tx, anchor.ty) = infer_tile_xy(*anchor.node, *anchor.spec);
    }
    return anchor;
}

bool host_extra_dim_scalar_at_anchor(const RealizationTree &rt,
                                     FuncId host_id,
                                     const FuncNode &host_node,
                                     const FuncScheduleSpec &host_spec,
                                     size_t d,
                                     const std::string &anchor_var) {
    if (d >= host_node.root_bounds.size() || d >= 32) return false;
    const std::string &hd_var = host_node.root_bounds[d].var;
    if (const LoopLevelNode *at_loop = rt.find_loop(host_id, 0, anchor_var)) {
        const int pure_dim = static_cast<int>(d);
        bool scalar_outside = false;
        for_each_ancestor_loop(rt.loops, at_loop->loop_id, [&](const LoopLevelNode &parent_loop) {
            if (parent_loop.touches_pure_dim(pure_dim) &&
                inner_dim_extent_below_loop(rt.loops, parent_loop, pure_dim) <= 1) {
                scalar_outside = true;
                return false;
            }
            return true;
        });
        return scalar_outside;
    }
    return hd_var == anchor_var || is_dim_hoisted_outside_spatial_tile(host_node, host_spec, hd_var);
}

double compute_outer_channel_recompute(const RealizationTree &rt,
                                       FuncId host_id,
                                       const FuncNode &host_node,
                                       const FuncScheduleSpec &host_spec,
                                       const std::string &anchor_var) {
    if (host_node.root_bounds.size() < 3 || host_spec.stages.empty() ||
        anchor_var.empty() || is_root_var_sentinel(anchor_var)) {
        return 1.0;
    }
    const uint64_t c_ext = dim_extent_u64(host_node, 2);
    if (c_ext < 2 || c_ext > kMaxRecomputedChannels) return 1.0;

    if (const LoopLevelNode *at_loop = rt.find_loop(host_id, 0, anchor_var)) {
        int64_t min_inner_c = static_cast<int64_t>(c_ext);
        for_each_ancestor_loop(rt.loops, at_loop->loop_id, [&](const LoopLevelNode &parent_loop) {
            if (parent_loop.touches_pure_dim(2)) {
                min_inner_c = (std::min)(min_inner_c, inner_dim_extent_below_loop(rt.loops, parent_loop, 2));
            }
            return true;
        });
        const uint64_t outer_c = ceil_div_u64(c_ext, static_cast<uint64_t>((std::max)(int64_t{1}, min_inner_c)));
        return static_cast<double>((std::max)(uint64_t{1}, outer_c));
    }
    return 1.0;
}

double compute_reduction_over_outer_extra_dim_recompute(const RealizationTree &rt,
                                                        const FuncNode &node,
                                                        const PerFuncFootprint &fp,
                                                        const HostTileAnchor &host,
                                                        const std::string &anchor_var) {
    if (!host.node || !host.spec || !host.fp || anchor_var.empty() || is_root_var_sentinel(anchor_var)) return 1.0;
    const size_t n_extra = (std::min)((std::min)(node.root_bounds.size(), host.node->root_bounds.size()),
                                      (std::min)(fp.req_box.size(), host.fp->req_box.size()));
    double factor = 1.0;
    for (size_t d = 2; d < n_extra; ++d) {
        const bool host_sliced_d = (host.fp->req_box[d] == 1 || host.node->root_bounds[d].var == anchor_var);
        if (host_sliced_d && fp.req_box[d] > 1 &&
            host_extra_dim_scalar_at_anchor(rt, host.id, *host.node, *host.spec, d, anchor_var)) {
            factor *= static_cast<double>(
                (std::max)(uint64_t{1}, (std::min)(dim_extent_u64(*host.node, d), static_cast<uint64_t>(fp.req_box[d]))));
        }
    }
    return factor;
}

uint64_t effective_unhoisted_extra_extent(const RealizationTree &rt,
                                          const FuncNode &node,
                                          const PerFuncFootprint &fp,
                                          const HostTileAnchor &host,
                                          const std::string &alloc_anchor_var) {
    uint64_t eff_extra_ext = extra_dims_extent_u64(node);
    if (fp.req_box.size() >= 3) {
        uint64_t sliced_prod = 1ULL;
        for (size_t d = 2; d < fp.req_box.size(); ++d) {
            sliced_prod = saturating_mul_u64(sliced_prod, static_cast<uint64_t>((std::max)(int64_t{1}, fp.req_box[d])));
        }
        eff_extra_ext = (std::min)(eff_extra_ext, sliced_prod);
    }
    if (!host.node || !host.spec || node.root_bounds.size() < 3 || host.node->root_bounds.size() < 3 ||
        alloc_anchor_var.empty() || is_root_var_sentinel(alloc_anchor_var)) {
        return eff_extra_ext;
    }
    for (size_t d = 2; d < (std::min)(node.root_bounds.size(), host.node->root_bounds.size()); ++d) {
        const bool host_sliced_d = (host.fp && d < host.fp->req_box.size() && host.fp->req_box[d] == 1) ||
                                   host.node->root_bounds[d].var == alloc_anchor_var;
        if (host_sliced_d && d < fp.req_box.size() && fp.req_box[d] > 1) continue;
        if (host_extra_dim_scalar_at_anchor(rt, host.id, *host.node, *host.spec, d, alloc_anchor_var) &&
            dim_extent_u64(node, d) == dim_extent_u64(*host.node, d)) {
            eff_extra_ext = (std::max)(uint64_t{1}, eff_extra_ext / (std::max)(uint64_t{1}, dim_extent_u64(node, d)));
        }
    }
    return eff_extra_ext;
}

std::string primary_stage_dim_var(const FuncNode &node, int stage_idx) {
    if (!node.root_bounds.empty()) return node.root_bounds[0].var;
    const StageDimsInfo dims = extract_stage_dims(node, nullptr, stage_idx);
    return !dims.pure_dims.empty() ? dims.pure_dims[0].var : std::string{};
}

bool is_x_tiled_outside_store_var_in_tree(const RealizationTree &rt,
                                          FuncId host_id,
                                          const FuncNode &host_node,
                                          const std::string &store_at_var,
                                          uint64_t host_tx,
                                          int natural_lanes) {
    const uint64_t w_h = dim_extent_u64(host_node, 0);
    if (host_tx >= w_h || store_at_var.empty() || is_root_var_sentinel(store_at_var)) {
        return false;
    }
    if (rt.find_loop(host_id, 0, store_at_var) != nullptr) {
        return rt.is_dim_tiled_at_or_outside(host_id, store_at_var, 0, static_cast<int64_t>(w_h));
    }
    if (const LoopLevelNode *upd_loop = rt.find_loop(host_id, -1, store_at_var)) {
        return is_dim_tiled_at_loop_node(rt.loops, *upd_loop, 0, static_cast<int64_t>(w_h));
    }
    return host_tx > static_cast<uint64_t>((std::max)(1, natural_lanes * 2));
}

bool is_inner_subtile_compute_at_in_tree(const RealizationTree &rt,
                                         FuncId anchor_id,
                                         const FuncNode &anchor_node,
                                         const std::string &compute_at_var) {
    if (compute_at_var.empty() || is_root_var_sentinel(compute_at_var)) return false;
    const LoopLevelNode *ln = rt.find_loop(anchor_id, 0, compute_at_var);
    if (!ln) ln = rt.find_loop(anchor_id, -1, compute_at_var);
    if (!ln || ln->is_rvar || ln->annotation == LoopAnnotation::GPUBlock ||
        ln->annotation == LoopAnnotation::GPUThread || ln->annotation == LoopAnnotation::GPULane ||
        ln->annotation == LoopAnnotation::Vectorize || ln->annotation == LoopAnnotation::Unroll) {
        return false;
    }
    const int d = ln->origin_dim;
    const std::string orig_var = (d == 0) ? primary_stage_dim_var(anchor_node, ln->stage_index) :
                                 (d > 0 && static_cast<size_t>(d) < anchor_node.root_bounds.size()) ?
                                            anchor_node.root_bounds[static_cast<size_t>(d)].var :
                                            std::string{};
    if (d < 0 || orig_var.empty() || orig_var == compute_at_var) return false;
    if (d == 0) return true;
    if (anchor_node.root_bounds.size() < 3 || dim_extent_u64(anchor_node, 0) > 4ULL) return false;
    return std::any_of(rt.loops.begin(), rt.loops.end(), [&](const LoopLevelNode &other) {
        return other.owner_func == anchor_id && other.stage_index == ln->stage_index &&
               other.annotation == LoopAnnotation::Vectorize && other.origin_dim == d;
    });
}

void populate_nested_footprint(const RealizationTree &rt,
                               const FuncNode &node,
                               const FuncScheduleSpec &spec,
                               const HostTileAnchor &host,
                               FuncId anchor_id,
                               const FuncNode *anchor_node,
                               uint64_t eff_extra_ext,
                               double overlap_x,
                               double overlap_y,
                               bool non_monotonic,
                               int nat_lanes,
                               PerFuncFootprint &fp) {
    const bool is_sliding = (spec.placement == PlacementKind::StoreAtComputeAt);
    const uint64_t w = dim_extent_u64(node, 0), h = dim_extent_u64(node, 1);
    const uint64_t bpp = bytes_per_point_u64(node);
    const std::string &x_tile_var = is_sliding ? spec.store_at_var : spec.compute_at_var;
    const bool x_untiled = host.node && host.spec &&
                           !is_x_tiled_outside_store_var_in_tree(rt, host.id, *host.node, x_tile_var, host.tx, nat_lanes);

    const double eff_overlap_x = x_untiled ? 1.0 : overlap_x;
    const double eff_overlap_y = (is_sliding && !non_monotonic && is_root_var_sentinel(spec.store_at_var)) ? 1.0 : overlap_y;

    double channel_recompute = 1.0;
    if (host.node && host.spec && host.node->root_bounds.size() >= 3 &&
        node.root_bounds.size() < host.node->root_bounds.size()) {
        channel_recompute = compute_outer_channel_recompute(rt, host.id, *host.node, *host.spec, spec.compute_at_var);
    }
    channel_recompute *= compute_reduction_over_outer_extra_dim_recompute(rt, node, fp, host, spec.compute_at_var);

    uint64_t alloc_x = (is_sliding && x_untiled) ? w : fp.req_tx;
    uint64_t alloc_y = fp.req_ty;
    if (!is_sliding && !spec.bound_extents.empty()) {
        const std::vector<std::string> pargs = get_pure_storage_args(node);
        uint64_t bound_extra = 1ULL;
        bool has_bound_extra = false;
        for (size_t d = 0; d < pargs.size(); ++d) {
            uint64_t d_ext = dim_extent_u64(node, d);
            for (const BoundExtentSpec &be : spec.bound_extents) {
                if (be.dim_var == pargs[d] && be.extent > 0) {
                    d_ext = (std::min)(d_ext, static_cast<uint64_t>(be.extent));
                    has_bound_extra |= (d >= 2);
                    break;
                }
            }
            if (d == 0) alloc_x = (std::min)(alloc_x, d_ext);
            else if (d == 1)
                alloc_y = (std::min)(alloc_y, d_ext);
            else
                bound_extra = saturating_mul_u64(bound_extra, d_ext);
        }
        if (has_bound_extra) eff_extra_ext = (std::min)(eff_extra_ext, bound_extra);
    }

    if (spec.align_modulus > 1) alloc_x = align_up_u64(alloc_x, static_cast<uint64_t>(spec.align_modulus));

    if (spec.fold_storage.has_value() && spec.fold_storage->factor > 0) {
        alloc_y = (std::min)(alloc_y, static_cast<uint64_t>(spec.fold_storage->factor));
    } else if (is_sliding) {
        if (is_root_var_sentinel(spec.store_at_var)) {
            alloc_y = h;
        } else if (!non_monotonic) {
            const uint64_t base_y = (std::max)(uint64_t{1}, (std::min)(h, host.ty));
            const uint64_t cum_halo_y = fp.req_ty > base_y ? (fp.req_ty - base_y) : 0ULL;
            const uint64_t warmup_rows =
                (std::max)(uint64_t{2}, (std::max)(uint64_t{1} + cum_halo_y, fp.max_cons_span_y + uint64_t{1}));
            uint64_t auto_fold_rows = 1ULL;
            while (auto_fold_rows < warmup_rows && auto_fold_rows < kMaxAutoFoldRows)
                auto_fold_rows <<= 1;
            alloc_y = (std::min)(alloc_y, auto_fold_rows);
        }
    }

    const uint64_t eff_alloc_y = is_sliding ? (std::max)(uint64_t{1}, alloc_y) : alloc_y;
    fp.alloc_bytes = saturating_mul_u64(saturating_mul_u64(saturating_mul_u64(alloc_x, eff_alloc_y), eff_extra_ext), bpp);
    if (!is_sliding && !node.is_output) {
        fp.alloc_bytes = (std::min)(fp.alloc_bytes, saturating_mul_u64(estimated_root_bytes_u64(node), 2ULL));
    }

    const FuncId eff_anchor_id = (anchor_node != nullptr) ? anchor_id : host.id;
    const FuncNode *eff_anchor_node = anchor_node ? anchor_node : host.node;
    const bool inner_subtile_site =
        !is_sliding && (spec.memory_type == MemoryType::Stack ||
                        (eff_anchor_node &&
                         is_inner_subtile_compute_at_in_tree(rt, eff_anchor_id, *eff_anchor_node, spec.compute_at_var)));
    if (inner_subtile_site) {
        fp.active_l1_bytes = fp.alloc_bytes;
    } else {
        const uint64_t active_rows = (std::min)((std::max)(uint64_t{1}, alloc_y), (std::max)(uint64_t{1}, fp.max_cons_span_y));
        const uint64_t active_x = !is_sliding ? alloc_x :
                                                (spec.align_modulus > 1 ? align_up_u64(fp.req_tx, static_cast<uint64_t>(spec.align_modulus)) :
                                                                          fp.req_tx);
        fp.active_l1_bytes = saturating_mul_u64(saturating_mul_u64(saturating_mul_u64(active_x, active_rows), eff_extra_ext), bpp);
    }
    fp.recompute_rho = (std::max)(1.0, host.rho * eff_overlap_x * eff_overlap_y * channel_recompute);
}

RealizationTree build_loop_skeleton_tree(const FuncGraphInfo &dag,
                                         const TraceReport *trace,
                                         const ScheduleTree &tree,
                                         const Subgraph &sg) {
    RealizationTree skel;
    const size_t n = dag.nodes.size();
    skel.func_group_sink = resolve_canonical_group_sinks(dag, tree);
    skel.primary_instance_for_func.assign(n, -1);
    if (n == 0) return skel;

    FuncBitSet needed(n);
    auto mark_id = [&](FuncId id) {
        if (id >= 0 && static_cast<size_t>(id) < n) needed.set(id);
    };
    for (int f_idx : sg.func_indices) {
        const FuncNode *node = dag.node_at(f_idx);
        if (!node) continue;
        const FuncScheduleSpec *spec = tree.spec_for(*node);
        mark_id(resolve_enclosing_root_host(dag, tree, f_idx, &skel.func_group_sink));
        if (!spec) continue;
        if (spec->placement == PlacementKind::ComputeRoot) {
            mark_id(f_idx);
            for (const StagingSpec &vn : spec->stagings) {
                if (vn.kind == StagingKind::SelfWrapRoot && !vn.anchor_func.empty()) {
                    const FuncId aid = dag.find_node_index(vn.anchor_func);
                    mark_id(aid);
                    if (aid != kInvalidFuncId) {
                        mark_id(resolve_enclosing_root_host(dag, tree, aid, &skel.func_group_sink));
                    }
                }
            }
        } else if (spec->placement == PlacementKind::ComputeAt || spec->placement == PlacementKind::StoreAtComputeAt) {
            if (!spec->compute_at_func.empty()) mark_id(dag.find_node_index(spec->compute_at_func));
            if (!spec->store_at_func.empty()) mark_id(dag.find_node_index(spec->store_at_func));
        }
    }

    needed.for_each([&](FuncId fid) {
        const size_t fi = static_cast<size_t>(fid);
        const FuncNode &node = dag.nodes[fi];
        const FuncScheduleSpec *spec = tree.spec_for(node);
        int raw_stages = num_func_stages(node);
        if (raw_stages <= 0 && spec && !spec->stages.empty() && !is_extern_func(node)) {
            for (const StageScheduleSpec &st : spec->stages) {
                raw_stages = (std::max)(raw_stages, st.stage_index + 1);
            }
        }
        const int num_instances = (std::max)(1, raw_stages);
        for (int s = 0; s < num_instances; ++s) {
            StageInstanceNode sn;
            sn.instance_id = static_cast<int>(skel.instances.size());
            sn.func_id = fid;
            sn.kind = (s == 0) ? StageInstanceKind::PureStage : StageInstanceKind::UpdateStage;
            sn.stage_index = s;
            sn.group_sink = skel.func_group_sink[fi];
            if (raw_stages > 0) {
                const StageScheduleSpec *st_spec = spec ? find_stage_spec(*spec, s) : nullptr;
                StageScheduleSpec default_st;
                default_st.stage_index = s;
                const SimulatedStage sim =
                    simulate_lenient_stage_loops(node, trace, st_spec ? *st_spec : default_st);
                const StageAnalysis *sa = find_stage_analysis(node, s);
                const bool stage_has_scan = sa && (sa->has_sequential_self_dep || sa->algebra.scan.has_value());
                append_simulated_stage_loops(
                    skel, sn, nullptr, fid, s, sim,
                    st_spec ? st_spec->sme_streaming_var() : std::string{}, stage_has_scan);
            }
            if (s == 0) skel.primary_instance_for_func[fi] = sn.instance_id;
            skel.instances.push_back(std::move(sn));
        }
    });
    return skel;
}

bool tree_covers_subgraph_hosts(const RealizationTree &rt,
                                const FuncGraphInfo &dag,
                                const ScheduleTree &tree,
                                const Subgraph &sg) {
    const size_t n = dag.nodes.size();
    if (rt.func_group_sink.size() < n || rt.primary_instance_for_func.size() < n) return false;
    auto has_host = [&](FuncId id) -> bool {
        return id < 0 || static_cast<size_t>(id) >= n || rt.primary_instance(id) != nullptr;
    };
    for (int f_idx : sg.func_indices) {
        const FuncNode *node = dag.node_at(f_idx);
        if (!node) continue;
        if (!has_host(resolve_enclosing_root_host(dag, tree, f_idx, &rt.func_group_sink))) return false;
        const FuncScheduleSpec *spec = tree.spec_for(*node);
        if (!spec) continue;
        if (spec->placement == PlacementKind::ComputeRoot && !has_host(f_idx)) return false;
        if (spec->placement == PlacementKind::ComputeAt || spec->placement == PlacementKind::StoreAtComputeAt) {
            if (!spec->compute_at_func.empty() && !has_host(dag.find_node_index(spec->compute_at_func))) return false;
            if (!spec->store_at_func.empty() && !has_host(dag.find_node_index(spec->store_at_func))) return false;
        }
    }
    return true;
}

RealizationTree build_realization_tree_from_sim(const FuncGraphInfo &dag,
                                                const TraceReport *trace,
                                                const ScheduleTree &tree,
                                                const HardwareModel &hw_model,
                                                const TuningConfig &tuning,
                                                int subgraph_id,
                                                const ScheduleSimulation &sim) {
    RealizationTree rt;
    const size_t n = dag.nodes.size();
    rt.func_group_sink = resolve_canonical_group_sinks(dag, tree);
    rt.anchored_target_mask = FuncBitSet(n);
    rt.anchored_children.assign(n, {});
    rt.func_to_group_id.assign(n, -1);
    rt.primary_instance_for_func.assign(n, -1);
    rt.gpu_shared_arena = sim.gpu_shared_arena;
    if (n == 0) return rt;

    for (size_t i = 0; i < n; ++i) {
        const FuncId child_id = static_cast<FuncId>(i);
        const FuncScheduleSpec *fs = tree.spec_for(dag.nodes[i]);
        if (!fs) continue;
        auto record_anchor = [&](const std::string &host_name) {
            if (host_name.empty() || is_root_var_sentinel(host_name)) return;
            const FuncId host_id = dag.find_node_index(host_name);
            if (host_id == kInvalidFuncId || host_id == child_id) return;
            rt.anchored_target_mask.set(host_id);
            auto &children = rt.anchored_children[static_cast<size_t>(host_id)];
            if (children.empty() || children.back() != child_id) children.push_back(child_id);
        };
        if (fs->placement == PlacementKind::ComputeAt || fs->placement == PlacementKind::StoreAtComputeAt) {
            record_anchor(fs->compute_at_func);
            if (fs->placement == PlacementKind::StoreAtComputeAt) record_anchor(fs->store_at_func);
        }
        if (fs->placement != PlacementKind::ComputeInline) record_anchor(fs->compute_with_func);
        std::function<void(const StagingSpec &)> record_staging_anchors = [&](const StagingSpec &vn) {
            record_anchor(vn.effective_anchor_func());
            record_anchor(vn.compute_with_peer_func);
            for (const StagingSpec &child : vn.nested_stagings) {
                record_staging_anchors(child);
            }
        };
        for (const StagingSpec &vn : fs->stagings) {
            record_staging_anchors(vn);
        }
    }

    Subgraph fallback_sg;
    const Subgraph *scoped_sg = (subgraph_id >= 0) ? resolve_subgraph(dag, subgraph_id, &fallback_sg) : nullptr;
    if (subgraph_id >= 0 && !scoped_sg) return rt;
    const FuncBitSet sg_mask = scoped_sg ? scoped_sg->member_mask() : FuncBitSet{};

    std::vector<FuncBitSet> sink_realized(n);
    FuncBitSet all_realized(n);
    std::vector<FuncBitSet> root_cw_adj(n);
    for (size_t i = 0; i < n; ++i) {
        const FuncId s = rt.func_group_sink[i];
        if (s >= 0 && static_cast<size_t>(s) < n) {
            sink_realized[static_cast<size_t>(s)].set(static_cast<int>(i));
            all_realized.set(static_cast<int>(i));
        }
        if (s != static_cast<FuncId>(i)) continue;
        const FuncScheduleSpec *fs = tree.spec_for(dag.nodes[i]);
        if (!fs || fs->placement == PlacementKind::ComputeInline || fs->compute_with_func.empty()) continue;
        const FuncId peer_id = dag.find_node_index(fs->compute_with_func);
        if (peer_id != kInvalidFuncId && peer_id != static_cast<FuncId>(i) &&
            rt.func_group_sink[static_cast<size_t>(peer_id)] == peer_id) {
            root_cw_adj[i].set(peer_id);
            root_cw_adj[static_cast<size_t>(peer_id)].set(static_cast<int>(i));
        }
    }

    std::vector<int> sink_to_group_id(n, -1);
    FuncBitSet active_realized(n);
    for (size_t s = 0; s < n; ++s) {
        if (rt.func_group_sink[s] != static_cast<FuncId>(s)) continue;
        const FuncBitSet &members = sink_realized[s];
        if (scoped_sg && (members & sg_mask).empty()) continue;

        FusionGroupNode gn;
        gn.group_id = static_cast<int>(rt.groups.size());
        gn.sink_func = static_cast<FuncId>(s);
        gn.realized_members = members;
        gn.uses_gpu = hw_model.caps.is_gpu;

        if (root_cw_adj[s].any()) {
            FuncBitSet cw_cluster(n);
            detail::SmallFuncIdStack cw_stack;
            cw_cluster.set(static_cast<int>(s));
            cw_stack.push_back(static_cast<FuncId>(s));
            while (!cw_stack.empty()) {
                root_cw_adj[static_cast<size_t>(cw_stack.pop_back())].for_each([&](FuncId nxt) {
                    if (!cw_cluster.test(nxt)) {
                        cw_cluster.set(nxt);
                        cw_stack.push_back(nxt);
                    }
                });
            }
            cw_cluster.reset(static_cast<int>(s));
            cw_cluster.for_each([&](FuncId peer) { gn.compute_with_peers.push_back(peer); });
        }

        const FuncBitSet other_realized = all_realized - members;
        FuncBitSet ext_sinks(n);
        for_each_in_producer_cone(dag, members, other_realized, [&](FuncId u, const FuncNode &unode) {
            if (rt.func_group_sink[static_cast<size_t>(u)] == kInlinedGroupSink) gn.inlined_members.set(u);
            detail::for_each_direct_producer_id(dag, unode, [&](FuncId pid) {
                if (other_realized.test(pid) && rt.func_group_sink[static_cast<size_t>(pid)] >= 0) {
                    ext_sinks.set(rt.func_group_sink[static_cast<size_t>(pid)]);
                }
            });
        });
        ext_sinks.for_each([&](FuncId ext_sink) { gn.external_producer_sinks.push_back(ext_sink); });
        gn.intermediate_sink_bytes =
            static_cast<uint64_t>((std::max)(int64_t{0}, intermediate_sink_bytes(dag, tree, static_cast<int>(s))));

        members.for_each([&](FuncId m) {
            rt.func_to_group_id[static_cast<size_t>(m)] = gn.group_id;
            active_realized.set(m);
            if (const FuncScheduleSpec *ms = tree.spec_for(dag.nodes[static_cast<size_t>(m)])) {
                gn.uses_gpu |= func_spec_touches_gpu(*ms);
            }
        });
        sink_to_group_id[s] = gn.group_id;
        rt.groups.push_back(std::move(gn));
    }
    if (rt.groups.empty()) return rt;

    for (size_t i = 0; i < n; ++i) {
        const FuncScheduleSpec *fs = tree.spec_for(dag.nodes[i]);
        if (!fs) continue;
        std::function<void(const StagingSpec &, const std::string &)> mark_staging_gpu =
            [&](const StagingSpec &vn, const std::string &inherited_anchor) {
                const std::string eff_anchor =
                    !vn.effective_anchor_func().empty() ? vn.effective_anchor_func() : inherited_anchor;
                if (staging_touches_gpu_recursive(vn)) {
                    const FuncId anchor_id =
                        (vn.kind == StagingKind::SelfWrapRoot && eff_anchor.empty()) ?
                            static_cast<FuncId>(i) :
                            dag.find_node_index(eff_anchor);
                    if (anchor_id != kInvalidFuncId && static_cast<size_t>(anchor_id) < n) {
                        const FuncId s = rt.func_group_sink[static_cast<size_t>(anchor_id)];
                        if (s >= 0 && sink_to_group_id[static_cast<size_t>(s)] >= 0) {
                            rt.groups[static_cast<size_t>(sink_to_group_id[static_cast<size_t>(s)])].uses_gpu = true;
                        }
                    }
                }
                for (const StagingSpec &child : vn.nested_stagings) {
                    mark_staging_gpu(child, eff_anchor);
                }
            };
        for (const StagingSpec &vn : fs->stagings) {
            mark_staging_gpu(vn, {});
        }
    }

    auto budget_for = [&](MemoryTierId tier, uint64_t fallback) {
        const uint64_t tb = tier_budget_bytes(hw_model, tuning, tier);
        return hw_model.memory.effective_budget(tier, tb > 0 ? tb : fallback);
    };
    const uint64_t l1_budget = budget_for(MemoryTierId::L1D, kFallbackL1Budget);
    const uint64_t l2_budget = budget_for(MemoryTierId::L2, kFallbackL2Budget);
    if (rt.gpu_shared_arena.peak_per_root.size() < n) {
        rt.gpu_shared_arena.reset(
            n, hw_model.memory.effective_budget(MemoryTierId::GPUShared, tuning.pruner.default_gpu_shared_bytes));
    }

    std::vector<std::vector<int>> func_stage_instances(n);
    std::vector<int> loop_owner_instance;

    active_realized.for_each([&](FuncId fid) {
        const size_t fi = static_cast<size_t>(fid);
        const FuncNode &node = dag.nodes[fi];
        const FuncScheduleSpec *spec = tree.spec_for(node);
        const FuncId gsink = rt.func_group_sink[fi];
        const int gid = (gsink >= 0 && static_cast<size_t>(gsink) < n) ? sink_to_group_id[static_cast<size_t>(gsink)] : -1;
        if (gid < 0) return;
        FusionGroupNode &gn = rt.groups[static_cast<size_t>(gid)];

        const EvaluatedFuncState *efs = (fi < sim.funcs.size()) ? &sim.funcs[fi] : nullptr;
        const std::vector<int64_t> cbox =
            (efs && !efs->compute_box.empty()) ? efs->compute_box : default_node_box(node);
        const uint64_t store_bytes =
            (efs && efs->store_box_bytes > 0) ? efs->store_box_bytes : compute_box_bytes(node, cbox);
        const double eval_mult = efs ? (std::max)(1.0, efs->evaluation_multiplier) : 1.0;

        const PlacementKind placement =
            (node.is_output || is_extern_func(node) || !spec) ? PlacementKind::ComputeRoot : spec->placement;
        const MemoryTierId mem_tier = resolve_memory_tier(
            spec ? spec->memory_type : MemoryType::Auto,
            placement == PlacementKind::ComputeRoot, gn.uses_gpu, store_bytes, l1_budget, l2_budget);

        const int raw_num_stages = num_func_stages(node);
        for (int s = 0, num_instances = (std::max)(1, raw_num_stages); s < num_instances; ++s) {
            StageInstanceNode sn;
            sn.instance_id = static_cast<int>(rt.instances.size());
            sn.func_id = fid;
            sn.kind = (s == 0) ? StageInstanceKind::PureStage : StageInstanceKind::UpdateStage;
            sn.stage_index = s;
            sn.group_sink = gsink;
            sn.memory_tier = mem_tier;
            sn.active_scope = ExecutionScope::Device;
            sn.compute_box = cbox;
            sn.alloc_bytes = (s == 0) ? store_bytes : 0;
            sn.active_tier_bytes = store_bytes;
            sn.recompute_multiplier = eval_mult;

            if (raw_num_stages > 0) {
                SimulatedStage local_sim;
                const SimulatedStage *sim_ptr =
                    (efs && static_cast<size_t>(s) < efs->stages.size() &&
                     (!efs->stages[static_cast<size_t>(s)].inner_to_outer.empty() || node.root_bounds.empty())) ?
                        &efs->stages[static_cast<size_t>(s)] :
                        &(local_sim = simulate_func_stage(node, trace, spec ? *spec : FuncScheduleSpec{}, s));

                const StageScheduleSpec *st_spec = spec ? find_stage_spec(*spec, s) : nullptr;
                const std::string sme_var = st_spec ? st_spec->sme_streaming_var() : std::string{};
                const StageAnalysis *sa = find_stage_analysis(node, s);
                const bool stage_has_scan = sa && (sa->has_sequential_self_dep || sa->algebra.scan.has_value());

                if (!sim_ptr->valid && st_spec) {
                    local_sim = simulate_lenient_stage_loops(node, trace, *st_spec);
                    sim_ptr = &local_sim;
                }
                if (sim_ptr->valid) {
                    gn.uses_gpu |= append_simulated_stage_loops(
                        rt, sn, &loop_owner_instance, fid, s, *sim_ptr, sme_var, stage_has_scan);
                    if (gn.uses_gpu) sn.gpu_threads = compute_stage_gpu_threads(*sim_ptr, placement, sn.compute_box);
                }
            }
            if (s == 0) rt.primary_instance_for_func[fi] = sn.instance_id;
            func_stage_instances[fi].push_back(sn.instance_id);
            gn.stage_instances.push_back(sn.instance_id);
            rt.instances.push_back(std::move(sn));
        }
    });

    active_realized.for_each_reverse([&](FuncId fid) {
        const size_t fi = static_cast<size_t>(fid);
        const FuncNode &node = dag.nodes[fi];
        const FuncScheduleSpec *spec = tree.spec_for(node);
        if (!spec || node.is_output || is_extern_func(node) ||
            (spec->placement != PlacementKind::ComputeAt && spec->placement != PlacementKind::StoreAtComputeAt)) {
            return;
        }
        const FuncId comp_host = dag.find_node_index(spec->compute_at_func);
        const int attach_lid =
            (comp_host != kInvalidFuncId && comp_host != fid) ?
                find_host_loop_id(rt, func_stage_instances, comp_host, spec->compute_at_var) :
                -1;

        int store_lid = attach_lid;
        if (spec->placement == PlacementKind::StoreAtComputeAt) {
            if (is_root_var_sentinel(spec->store_at_var)) {
                store_lid = -1;
            } else if (!spec->store_at_var.empty()) {
                const FuncId store_host = dag.find_node_index(
                    spec->store_at_func.empty() ? spec->compute_at_func : spec->store_at_func);
                store_lid = (store_host != kInvalidFuncId && store_host != fid) ?
                                find_host_loop_id(rt, func_stage_instances, store_host, spec->store_at_var) :
                                attach_lid;
            }
        }
        const ExecutionScope inherited_scope =
            (attach_lid >= 0) ? derive_attached_scope(rt, loop_owner_instance, attach_lid) : ExecutionScope::Device;

        uint64_t step_bytes = 0;
        if (spec->placement == PlacementKind::StoreAtComputeAt && attach_lid >= 0 && comp_host != kInvalidFuncId) {
            if (const FuncNode *hnode = dag.node_at(comp_host)) {
                if (const FuncScheduleSpec *hspec = tree.spec_for(*hnode)) {
                    const auto step_box = required_producer_box_at(dag, trace, node, *hnode, *hspec, spec->compute_at_var);
                    if (!step_box.empty()) step_bytes = compute_box_bytes(node, step_box);
                }
            }
        }
        for (int iid : func_stage_instances[fi]) {
            StageInstanceNode &sn = rt.instances[static_cast<size_t>(iid)];
            sn.attach_loop_id = attach_lid;
            sn.store_loop_id = store_lid;
            sn.active_scope = inherited_scope;
            if (step_bytes > 0) sn.active_tier_bytes = (std::min)(sn.active_tier_bytes, step_bytes);
        }
    });

    active_realized.for_each([&](FuncId fid) {
        const auto &inst_ids = func_stage_instances[static_cast<size_t>(fid)];
        for (size_t k = 0; k < inst_ids.size(); ++k) {
            const StageInstanceNode &sn = rt.instances[static_cast<size_t>(inst_ids[k])];
            if (sn.attach_loop_id >= 0) {
                rt.loops[static_cast<size_t>(sn.attach_loop_id)].compute_at_instances.push_back(sn.instance_id);
            }
            if (k == 0 && sn.store_loop_id >= 0) {
                auto &sfuncs = rt.loops[static_cast<size_t>(sn.store_loop_id)].store_at_funcs;
                if (std::find(sfuncs.begin(), sfuncs.end(), fid) == sfuncs.end()) sfuncs.push_back(fid);
            }
        }
    });

    {
        Subgraph all_sg;
        const Subgraph *fp_sg = scoped_sg;
        if (!fp_sg) {
            all_sg.id = -1;
            all_sg.func_indices.resize(n);
            for (size_t i = 0; i < n; ++i) {
                all_sg.func_indices[i] = static_cast<int>(i);
            }
            fp_sg = &all_sg;
        }
        const SubgraphFootprintPlan fp_plan = rt.compute_footprints(dag, trace, tree, *fp_sg, hw_model.raw_profile);
        active_realized.for_each([&](FuncId fid) {
            const auto fp_it = fp_plan.by_func.find(fid);
            if (fp_it == fp_plan.by_func.end()) return;
            const size_t fi = static_cast<size_t>(fid);
            const FuncNode &node = dag.nodes[fi];
            const FuncScheduleSpec *spec = tree.spec_for(node);
            const PlacementKind placement =
                (node.is_output || is_extern_func(node) || !spec) ? PlacementKind::ComputeRoot : spec->placement;
            if (placement != PlacementKind::ComputeAt && placement != PlacementKind::StoreAtComputeAt) {
                return;
            }
            const PerFuncFootprint &fp = fp_it->second;
            const FusionGroupNode *gn = rt.group_for_func(fid);
            const bool group_uses_gpu = gn && gn->uses_gpu;
            const MemoryTierId updated_tier = resolve_memory_tier(
                spec->memory_type, false, group_uses_gpu, fp.alloc_bytes, l1_budget, l2_budget);
            const auto &inst_ids = func_stage_instances[fi];
            for (size_t k = 0; k < inst_ids.size(); ++k) {
                StageInstanceNode &sn = rt.instances[static_cast<size_t>(inst_ids[k])];
                sn.alloc_bytes = (k == 0) ? fp.alloc_bytes : 0;
                sn.active_tier_bytes = fp.active_l1_bytes > 0 ? fp.active_l1_bytes : fp.alloc_bytes;
                sn.recompute_multiplier = (std::max)(1.0, fp.recompute_rho);
                sn.memory_tier = updated_tier;
            }
        });
    }

    struct StagingInstanceRecord {
        int instance_id = -1;
        int root_staging_index = -1;
        int depth = 0;
        bool via_split_cone = false;
        StagingKind kind = StagingKind::WrapEdge;
        std::string eff_anchor_func;
        std::string compute_at_var;
        std::vector<std::string> eff_consumer_funcs;
    };
    std::vector<std::vector<StagingInstanceRecord>> func_staging_instances(n);

    for (size_t i = 0; i < n; ++i) {
        const FuncId pid = static_cast<FuncId>(i);
        const FuncNode &pnode = dag.nodes[i];
        const FuncScheduleSpec *pspec = tree.spec_for(pnode);
        if (!pspec || pspec->stagings.empty()) continue;

        std::function<void(const std::vector<StagingSpec> &, int, int, int, const std::string &, const std::vector<std::string> &, bool)>
            materialize_stagings = [&](const std::vector<StagingSpec> &staging_list,
                                       int parent_inst_id,
                                       int root_si,
                                       int depth,
                                       const std::string &inherited_anchor,
                                       const std::vector<std::string> &inherited_consumers,
                                       bool inherited_split_cone) {
                for (size_t si = 0; si < staging_list.size(); ++si) {
                    const StagingSpec &vn = staging_list[si];
                    const int cur_root_si = (depth == 0) ? static_cast<int>(si) : root_si;
                    const bool is_root_virtual =
                        depth == 0 &&
                        (vn.kind == StagingKind::SelfWrapRoot || vn.kind == StagingKind::FactorReduction) &&
                        vn.anchor_func.empty();
                    std::string eff_anchor_name = vn.effective_anchor_func();
                    if (eff_anchor_name.empty() && !is_root_virtual) {
                        eff_anchor_name = inherited_anchor;
                    }
                    const std::vector<std::string> &eff_consumers =
                        !vn.consumer_funcs.empty() ? vn.consumer_funcs : inherited_consumers;
                    const bool via_split_cone = inherited_split_cone || (vn.kind == StagingKind::SplitCone);

                    const FuncId anchor_id =
                        is_root_virtual ? kInvalidFuncId : dag.find_node_index(eff_anchor_name);
                    const FuncId target_sink =
                        (!is_root_virtual && anchor_id != kInvalidFuncId && static_cast<size_t>(anchor_id) < n) ?
                            rt.func_group_sink[static_cast<size_t>(anchor_id)] :
                            (parent_inst_id >= 0 ? rt.instances[static_cast<size_t>(parent_inst_id)].group_sink :
                                                   rt.func_group_sink[i]);
                    if (target_sink < 0 || static_cast<size_t>(target_sink) >= n) continue;
                    const int gid = sink_to_group_id[static_cast<size_t>(target_sink)];
                    if (gid < 0) continue;
                    FusionGroupNode &gn = rt.groups[static_cast<size_t>(gid)];

                    StageInstanceNode vsn;
                    vsn.instance_id = static_cast<int>(rt.instances.size());
                    vsn.func_id = pid;
                    vsn.kind = to_stage_instance_kind(vn.kind);
                    vsn.stage_index = vn.stage_index;
                    vsn.staging_index = static_cast<int>(si);
                    vsn.parent_staging_instance = parent_inst_id;
                    vsn.group_sink = target_sink;

                    if (!is_root_virtual && anchor_id != kInvalidFuncId) {
                        vsn.attach_loop_id = find_host_loop_id(rt, func_stage_instances, anchor_id, vn.compute_at_var);
                        vsn.store_loop_id =
                            is_root_var_sentinel(vn.store_at_var) ? -1 :
                            !vn.store_at_var.empty()              ? find_host_loop_id(rt, func_stage_instances, anchor_id, vn.store_at_var) :
                                                                    vsn.attach_loop_id;
                    }
                    vsn.active_scope = (vsn.attach_loop_id >= 0) ?
                                           derive_attached_scope(rt, loop_owner_instance, vsn.attach_loop_id) :
                                           ExecutionScope::Device;

                    if (!is_root_virtual && anchor_id != kInvalidFuncId && !vn.compute_at_var.empty()) {
                        if (const FuncNode *anchor_node = dag.node_at(anchor_id)) {
                            if (const FuncScheduleSpec *anchor_spec = tree.spec_for(*anchor_node)) {
                                vsn.compute_box = required_producer_box_at(
                                    dag, trace, pnode, *anchor_node, *anchor_spec, vn.compute_at_var);
                            }
                        }
                    }
                    if (vsn.compute_box.empty()) {
                        vsn.compute_box = default_node_box(pnode);
                    }
                    for (const BoundExtentSpec &be : vn.bound_extents) {
                        if (be.extent < 1) continue;
                        int bd = -1;
                        if (parse_dollar_dim(be.dim_var, &bd)) {
                            if (bd >= 0 && static_cast<size_t>(bd) < vsn.compute_box.size()) {
                                vsn.compute_box[static_cast<size_t>(bd)] =
                                    (std::min)(vsn.compute_box[static_cast<size_t>(bd)], static_cast<int64_t>(be.extent));
                            }
                            continue;
                        }
                        for (size_t d = 0; d < pnode.root_bounds.size() && d < vsn.compute_box.size(); ++d) {
                            if (pnode.root_bounds[d].var == be.dim_var) {
                                vsn.compute_box[d] = (std::min)(vsn.compute_box[d], static_cast<int64_t>(be.extent));
                                break;
                            }
                        }
                    }

                    vsn.alloc_bytes = (vn.est_bytes > 0) ? vn.est_bytes : compute_box_bytes(pnode, vsn.compute_box);
                    vsn.active_tier_bytes = vsn.alloc_bytes;

                    MemoryType eff_mem = vn.memory_type;
                    if (vn.kind == StagingKind::SelfWrapRoot && eff_mem == MemoryType::Auto) {
                        eff_mem = gn.uses_gpu ? MemoryType::GPUShared : MemoryType::Stack;
                    }
                    const bool wrapper_has_gpu =
                        std::any_of(vn.wrapper_stages.begin(), vn.wrapper_stages.end(), wrapper_stage_touches_gpu);
                    if (!vn.wrapper_stages.empty()) {
                        if (gn.uses_gpu || is_gpu_shared_mem_type(eff_mem) || wrapper_has_gpu) {
                            gn.uses_gpu = true;
                            vsn.gpu_threads = infer_wrapper_stages_gpu_threads(vn.wrapper_stages, pnode, vsn.compute_box);
                        }
                    } else if (gn.uses_gpu || is_gpu_shared_mem_type(eff_mem)) {
                        gn.uses_gpu = true;
                        vsn.gpu_threads = compute_virtual_gpu_threads(vn, pnode, is_root_virtual);
                    }

                    vsn.memory_tier = resolve_memory_tier(
                        eff_mem, is_root_virtual && vn.kind != StagingKind::SelfWrapRoot,
                        gn.uses_gpu, vsn.alloc_bytes, l1_budget, l2_budget);

                    if (gn.uses_gpu && vsn.alloc_bytes > 0 &&
                        (vn.kind == StagingKind::SplitCone || (vn.kind == StagingKind::SelfWrapRoot && !is_root_virtual)) &&
                        (is_gpu_shared_mem_type(eff_mem) || (vn.kind == StagingKind::SelfWrapRoot && eff_mem == MemoryType::Tile))) {
                        const int birth = (anchor_id != kInvalidFuncId) ? static_cast<int>(anchor_id) : static_cast<int>(pid);
                        const int death = compute_gpu_shared_death_step(dag, tree, static_cast<int>(target_sink), birth, {{birth, 0}});
                        rt.gpu_shared_arena.reserve(static_cast<int>(target_sink), birth, death, vsn.alloc_bytes);
                    }

                    const int created_inst_id = vsn.instance_id;
                    if (vsn.attach_loop_id >= 0) {
                        rt.loops[static_cast<size_t>(vsn.attach_loop_id)].compute_at_instances.push_back(created_inst_id);
                    }
                    func_staging_instances[i].push_back(StagingInstanceRecord{
                        created_inst_id, cur_root_si, depth, via_split_cone, vn.kind,
                        eff_anchor_name, vn.compute_at_var, eff_consumers});
                    gn.stage_instances.push_back(created_inst_id);
                    rt.instances.push_back(std::move(vsn));

                    if (!vn.nested_stagings.empty()) {
                        materialize_stagings(vn.nested_stagings, created_inst_id, cur_root_si, depth + 1,
                                             eff_anchor_name, eff_consumers, via_split_cone);
                    }
                }
            };

        materialize_stagings(pspec->stagings, -1, -1, 0, {}, {}, false);
    }

    if (!rt.instances.empty()) {
        std::vector<uint8_t> reachable(rt.instances.size(), 0);
        std::function<void(int)> mark_inst;
        std::function<void(int)> mark_loop = [&](int lid) {
            if (lid < 0 || static_cast<size_t>(lid) >= rt.loops.size()) return;
            const LoopLevelNode &ln = rt.loops[static_cast<size_t>(lid)];
            for (int cid : ln.compute_at_instances)
                mark_inst(cid);
            for (int ch : ln.child_loops)
                mark_loop(ch);
        };
        mark_inst = [&](int iid) {
            if (iid < 0 || static_cast<size_t>(iid) >= rt.instances.size() || reachable[static_cast<size_t>(iid)]) return;
            reachable[static_cast<size_t>(iid)] = 1;
            for (int tl : rt.instances[static_cast<size_t>(iid)].outer_to_inner_loops) {
                if (rt.loops[static_cast<size_t>(tl)].parent_loop_id < 0) mark_loop(tl);
            }
        };
        for (const FusionGroupNode &gn : rt.groups) {
            for (int iid : gn.stage_instances) {
                if (rt.instances[static_cast<size_t>(iid)].attach_loop_id < 0) mark_inst(iid);
            }
            for (int iid : gn.stage_instances) {
                if (reachable[static_cast<size_t>(iid)]) continue;
                StageInstanceNode &sn = rt.instances[static_cast<size_t>(iid)];
                if (sn.attach_loop_id >= 0 && static_cast<size_t>(sn.attach_loop_id) < rt.loops.size()) {
                    auto &cvec = rt.loops[static_cast<size_t>(sn.attach_loop_id)].compute_at_instances;
                    cvec.erase(std::remove(cvec.begin(), cvec.end(), iid), cvec.end());
                }
                sn.attach_loop_id = -1;
                mark_inst(iid);
            }
        }
    }

    for (FusionGroupNode &gn : rt.groups) {
        gn.realized_members.for_each([&](FuncId cons_idx) {
            const FuncNode *cons_ptr = dag.node_at(cons_idx);
            if (!cons_ptr) return;
            const FuncNode &cons_node = *cons_ptr;
            const FuncScheduleSpec *cons_spec = tree.spec_for(cons_node);
            const auto &cons_insts = func_stage_instances[static_cast<size_t>(cons_idx)];

            for_each_effective_read_edge(dag, tree, cons_idx, [&](const EffectiveReadEdge &eff) {
                const FuncNode *prod_ptr = dag.node_at(eff.producer_idx);
                if (!prod_ptr) return;
                const FuncNode &prod_node = *prod_ptr;
                const FuncScheduleSpec *prod_spec = tree.spec_for(prod_node);

                ResolvedEdgeNode ren;
                ren.edge_id = static_cast<int>(rt.edges.size());
                ren.producer_func = eff.producer_idx;
                ren.consumer_func = eff.consumer_idx;
                ren.consumer_stage = eff.consumer_stage;
                ren.via_split_cone = eff.via_split_cone;
                ren.call_site_count = eff.call_site_count;
                ren.relation = eff.relation;

                const StageInstanceNode *cons_sn =
                    !cons_insts.empty() ? &rt.instances[static_cast<size_t>(cons_insts.front())] : nullptr;
                for (int iid : cons_insts) {
                    if (rt.instances[static_cast<size_t>(iid)].stage_index == eff.consumer_stage) {
                        cons_sn = &rt.instances[static_cast<size_t>(iid)];
                        break;
                    }
                }
                if (cons_sn) {
                    ren.enclosing_loop_id = !cons_sn->outer_to_inner_loops.empty() ?
                                                cons_sn->outer_to_inner_loops.back() :
                                                cons_sn->attach_loop_id;
                }

                const StageInstanceNode *staging_sn = nullptr;
                const StagingInstanceRecord *matched_srec = nullptr;
                if (prod_spec && static_cast<size_t>(eff.producer_idx) < n) {
                    int best_depth = -1;
                    int matched_split_root = -1;
                    for (const StagingInstanceRecord &srec : func_staging_instances[static_cast<size_t>(eff.producer_idx)]) {
                        const StageInstanceNode &cand_sn = rt.instances[static_cast<size_t>(srec.instance_id)];
                        if (cand_sn.group_sink != gn.sink_func) continue;
                        if (eff.via_split_cone && srec.via_split_cone &&
                            (srec.kind == StagingKind::SplitCone || srec.kind == StagingKind::WrapEdge) &&
                            (matched_split_root < 0 || srec.root_staging_index == matched_split_root) &&
                            staging_targets_consumer(srec.eff_anchor_func, srec.eff_consumer_funcs,
                                                     cons_node.name, gn.sink_func, dag, rt.func_group_sink)) {
                            if (matched_split_root < 0 || srec.depth >= best_depth) {
                                matched_split_root = srec.root_staging_index;
                                best_depth = srec.depth;
                                staging_sn = &cand_sn;
                                matched_srec = &srec;
                            }
                        } else if (!eff.via_split_cone && !srec.via_split_cone &&
                                   srec.kind == StagingKind::WrapEdge &&
                                   staging_targets_consumer(srec.eff_anchor_func, srec.eff_consumer_funcs,
                                                            cons_node.name, gn.sink_func, dag, rt.func_group_sink) &&
                                   srec.depth >= best_depth) {
                            best_depth = srec.depth;
                            staging_sn = &cand_sn;
                            matched_srec = &srec;
                        }
                    }
                }

                if (staging_sn) {
                    ren.source_tier = staging_sn->memory_tier;
                } else if (const StageInstanceNode *prod_prim = rt.primary_instance(eff.producer_idx)) {
                    ren.source_tier = prod_prim->memory_tier;
                } else if (prod_spec) {
                    const bool prod_at_root = prod_node.is_output || is_extern_func(prod_node) ||
                                              prod_spec->placement == PlacementKind::ComputeRoot;
                    ren.source_tier = resolve_memory_tier(
                        prod_spec->memory_type, prod_at_root, gn.uses_gpu,
                        static_cast<uint64_t>((std::max)(int64_t{1}, prod_node.estimated_root_bytes)),
                        l1_budget, l2_budget);
                }

                std::vector<int64_t> cons_eval_box =
                    (cons_sn && !cons_sn->compute_box.empty()) ? cons_sn->compute_box : default_node_box(cons_node);
                std::string direct_at_var;
                if (matched_srec && matched_srec->eff_anchor_func == cons_node.name &&
                    !matched_srec->compute_at_var.empty()) {
                    direct_at_var = matched_srec->compute_at_var;
                } else if (prod_spec &&
                           (prod_spec->placement == PlacementKind::ComputeAt ||
                            prod_spec->placement == PlacementKind::StoreAtComputeAt) &&
                           prod_spec->compute_at_func == cons_node.name && !prod_spec->compute_at_var.empty()) {
                    direct_at_var = prod_spec->compute_at_var;
                }

                if (!direct_at_var.empty() && cons_spec) {
                    for (const StageScheduleSpec &cst : cons_spec->stages) {
                        if (const auto fp = compute_loop_footprint(cons_node, trace, cst, direct_at_var)) {
                            cons_eval_box = fp->pure_box;
                            break;
                        }
                    }
                    ren.req_box = required_producer_box_at(dag, trace, prod_node, cons_node, *cons_spec, direct_at_var);
                }
                if (ren.req_box.empty()) {
                    ren.req_box = compute_exact_producer_box_extents(dag, prod_node, cons_node, cons_eval_box);
                }
                if (ren.req_box.empty()) ren.req_box = default_node_box(prod_node);

                ren.reuse_ratio = ren.relation.reuse_ratio(cons_eval_box, ren.req_box);
                gn.resolved_edges.push_back(ren.edge_id);
                rt.edges.push_back(std::move(ren));
            });
        });

        if (gn.sink_func >= 0 && static_cast<size_t>(gn.sink_func) < rt.gpu_shared_arena.peak_per_root.size()) {
            gn.peak_shared_bytes = rt.gpu_shared_arena.peak_per_root[static_cast<size_t>(gn.sink_func)];
        }
        for (int iid : gn.stage_instances) {
            const StageInstanceNode &sn = rt.instances[static_cast<size_t>(iid)];
            for (size_t d = 0; d < 3; ++d)
                gn.max_gpu_threads[d] = (std::max)(gn.max_gpu_threads[d], sn.gpu_threads[d]);
            if (sn.memory_tier == MemoryTierId::GPUShared || sn.memory_tier == MemoryTierId::GPUSharedAsync) {
                gn.uses_gpu = true;
                gn.peak_shared_bytes = (std::max)(gn.peak_shared_bytes, sn.alloc_bytes);
            }
        }
    }
    return rt;
}

}  // namespace

std::vector<FuncId> resolve_canonical_group_sinks(const FuncGraphInfo &dag, const ScheduleTree &tree) {
    const int n = static_cast<int>(dag.nodes.size());
    std::vector<FuncId> sink(static_cast<size_t>(n), kUnresolvedGroupSink);

    std::function<FuncId(int, int)> resolve = [&](int i, int depth) -> FuncId {
        const size_t ui = static_cast<size_t>(i);
        if (sink[ui] != kUnresolvedGroupSink && sink[ui] != kVisitingGroupSink) return sink[ui];
        sink[ui] = kVisitingGroupSink;

        const FuncNode &node = dag.nodes[ui];
        const FuncScheduleSpec *spec = tree.spec_for(node);
        FuncId s = static_cast<FuncId>(i);
        if (!spec) {
            s = (node.is_wrapper && node.producers.empty()) ? kInlinedGroupSink : static_cast<FuncId>(i);
        } else if (node.is_output || is_extern_func(node) || spec->placement == PlacementKind::ComputeRoot) {
            s = static_cast<FuncId>(i);
        } else if (spec->placement == PlacementKind::ComputeInline) {
            s = kInlinedGroupSink;
        } else if (spec->placement == PlacementKind::ComputeAt || spec->placement == PlacementKind::StoreAtComputeAt) {
            const FuncId host_id = dag.find_node_index(spec->compute_at_func);
            if (host_id != kInvalidFuncId && host_id != static_cast<FuncId>(i) && depth < n &&
                sink[static_cast<size_t>(host_id)] != kVisitingGroupSink) {
                s = resolve(static_cast<int>(host_id), depth + 1);
            }
        }
        return sink[ui] = s;
    };
    for (int i = 0; i < n; ++i)
        resolve(i, 0);
    return sink;
}

FuncId resolve_enclosing_root_host(const FuncGraphInfo &dag,
                                   const ScheduleTree &tree,
                                   FuncId start_idx,
                                   const std::vector<FuncId> *canonical_sinks) {
    FuncId curr = start_idx;
    for (size_t hop = 0; hop <= dag.nodes.size(); ++hop) {
        const FuncNode *node = dag.node_at(curr);
        if (!node) return start_idx;
        const FuncScheduleSpec *spec = tree.spec_for(*node);
        if (!spec || spec->placement == PlacementKind::ComputeRoot) return curr;
        if (canonical_sinks && curr >= 0 && static_cast<size_t>(curr) < canonical_sinks->size()) {
            const FuncId cs = (*canonical_sinks)[static_cast<size_t>(curr)];
            if (cs >= 0 && cs != curr) {
                if (const FuncNode *cs_node = dag.node_at(cs)) {
                    const FuncScheduleSpec *cs_spec = tree.spec_for(*cs_node);
                    if (!cs_spec || cs_spec->placement == PlacementKind::ComputeRoot) return cs;
                }
            }
        }
        const std::string &anchor_name =
            !spec->compute_at_func.empty() ? spec->compute_at_func : spec->store_at_func;
        const FuncId next = !anchor_name.empty()            ? dag.find_node_index(anchor_name) :
                            !node->consumer_indices.empty() ? node->consumer_indices[0] :
                            !node->consumers.empty()        ? dag.find_node_index(node->consumers[0]) :
                                                              kInvalidFuncId;
        if (next == kInvalidFuncId || next == curr) return curr;
        curr = next;
    }
    return start_idx;
}

bool is_dim_hoisted_outside_spatial_tile(const FuncNode &host_node,
                                         const FuncScheduleSpec &host_spec,
                                         const std::string &dim_var) {
    if (dim_var.empty() || host_spec.stages.empty()) return false;
    int dim_idx = -1;
    if (!parse_dollar_dim(dim_var, &dim_idx)) {
        for (size_t d = 0; d < host_node.root_bounds.size(); ++d) {
            if (host_node.root_bounds[d].var == dim_var) {
                dim_idx = static_cast<int>(d);
                break;
            }
        }
        if (dim_idx < 0) {
            const std::vector<std::string> pargs = get_pure_storage_args(host_node);
            if (const auto it = std::find(pargs.begin(), pargs.end(), dim_var); it != pargs.end()) {
                dim_idx = static_cast<int>(it - pargs.begin());
            }
        }
    }
    if (dim_idx < 2 || dim_idx >= 32) return false;

    const StageScheduleSpec *s0 = find_stage_spec(host_spec, 0);
    const SimulatedStage sim =
        simulate_lenient_stage_loops(host_node, nullptr, s0 ? *s0 : host_spec.stages[0]);
    if (!sim.valid || sim.inner_to_outer.empty()) return false;

    constexpr uint32_t kSpatialMask = 0x3u;
    const uint32_t dim_bit = uint32_t{1} << dim_idx;
    int min_dim_pos = -1;
    for (size_t i = 0; i < sim.inner_to_outer.size(); ++i) {
        const SimulatedLoop &sl = sim.inner_to_outer[i];
        if (!sl.is_rvar && (sl.origin_dim_mask & dim_bit) != 0u) {
            min_dim_pos = static_cast<int>(i);
            break;
        }
    }
    if (min_dim_pos <= 0) return false;

    bool has_inner_spatial = false;
    for (int i = 0; i < min_dim_pos; ++i) {
        const SimulatedLoop &sl = sim.inner_to_outer[static_cast<size_t>(i)];
        if (!sl.is_rvar && (sl.origin_dim_mask & kSpatialMask) != 0u) {
            has_inner_spatial = true;
            break;
        }
    }
    if (!has_inner_spatial) return false;

    for (size_t i = static_cast<size_t>(min_dim_pos) + 1; i < sim.inner_to_outer.size(); ++i) {
        const SimulatedLoop &sl = sim.inner_to_outer[i];
        if (!sl.is_rvar && (sl.origin_dim_mask & kSpatialMask) != 0u) return false;
    }
    return true;
}

void collect_realization_read_leaves(int consumer_idx,
                                     uint64_t curr_tx,
                                     uint64_t curr_ty,
                                     const ScheduleTree &candidate,
                                     const FuncGraphInfo &dag,
                                     std::map<int, std::pair<uint64_t, uint64_t>> *leaf_boxes,
                                     uint64_t *external_input_tile_bytes,
                                     std::unordered_set<int> *visited) {
    if (!visited->insert(consumer_idx).second) return;
    const FuncNode *cnode_ptr = dag.node_at(consumer_idx);
    if (!cnode_ptr) return;
    const FuncNode &cnode = *cnode_ptr;

    detail::for_each_direct_producer_id(dag, cnode, [&](FuncId p_idx) {
        const FuncNode *pnode = dag.node_at(p_idx);
        if (!pnode) return;
        const PropagatedTileBox pbox = propagate_tile_across_edge(
            dag, curr_tx, curr_ty, nullptr, nullptr, cnode, *pnode, summarize_edge(*pnode, cnode));
        if (const FuncScheduleSpec *pspec = candidate.spec_for(*pnode);
            pspec && pspec->placement == PlacementKind::ComputeInline) {
            collect_realization_read_leaves(
                p_idx, pbox.nx, pbox.ny, candidate, dag, leaf_boxes, external_input_tile_bytes, visited);
        } else {
            auto &box = (*leaf_boxes)[p_idx];
            box.first = (std::max)(box.first, pbox.nx);
            box.second = (std::max)(box.second, pbox.ny);
        }
    });

    if (!cnode.producer_indices.empty() || !cnode.producers.empty() || !cnode.incoming_edges.empty()) return;
    int64_t total_loads = 0;
    for (const auto &st : cnode.stages)
        total_loads += st.ops.loads;
    if (total_loads <= 0) return;

    uint64_t in_bpp = cnode.is_wrapper ? bytes_per_point_u64(cnode) : 0ULL;
    if (!cnode.is_wrapper) {
        for (const auto &arg : dag.inferred_args) {
            if (arg.is_input() && arg.is_buffer()) in_bpp += static_cast<uint64_t>((std::max)(1, arg.type.bytes()));
        }
        if (in_bpp == 0) in_bpp = bytes_per_point_u64(cnode);
    }
    uint64_t extra_ext = 1ULL;
    for (size_t d = 2; d < cnode.root_bounds.size(); ++d) {
        const uint64_t ext = dim_extent_u64(cnode, d);
        if (ext <= 4ULL) extra_ext = saturating_mul_u64(extra_ext, ext);
    }
    *external_input_tile_bytes = saturating_add_u64(
        *external_input_tile_bytes,
        saturating_mul_u64(saturating_mul_u64(saturating_mul_u64(curr_tx, curr_ty), extra_ext), in_bpp));
}

RealizationTree build_realization_tree(const FuncGraphInfo &dag,
                                       const TraceReport *trace,
                                       const ScheduleTree &tree,
                                       const HardwareModel &hw_model,
                                       const TuningConfig &tuning,
                                       int subgraph_id) {
    return build_realization_tree_from_sim(
        dag, trace, tree, hw_model, tuning, subgraph_id, simulate_schedule(dag, trace, tree, hw_model, subgraph_id));
}

const LoopLevelNode *RealizationTree::find_loop(FuncId owner, int stage_idx, const std::string &var_name) const {
    if (owner < 0 || var_name.empty()) return nullptr;
    if (stage_idx == 0) {
        if (const StageInstanceNode *prim = primary_instance(owner);
            prim && prim->kind == StageInstanceKind::PureStage && prim->stage_index == 0) {
            for (int lid : prim->outer_to_inner_loops) {
                if (lid >= 0 && static_cast<size_t>(lid) < loops.size() &&
                    loops[static_cast<size_t>(lid)].var_name == var_name) {
                    return &loops[static_cast<size_t>(lid)];
                }
            }
            return nullptr;
        }
    }
    for (const LoopLevelNode &ln : loops) {
        if (ln.owner_func == owner && (stage_idx < 0 || ln.stage_index == stage_idx) && ln.var_name == var_name) {
            return &ln;
        }
    }
    return nullptr;
}

bool RealizationTree::is_dim_tiled_at_or_outside(FuncId host_func,
                                                 const std::string &at_var,
                                                 int pure_dim,
                                                 int64_t full_dim_extent) const {
    if (pure_dim < 0 || pure_dim >= 32 || full_dim_extent <= 1) return false;
    const LoopLevelNode *at_loop = find_loop(host_func, 0, at_var);
    return at_loop && is_dim_tiled_at_loop_node(loops, *at_loop, pure_dim, full_dim_extent);
}

bool RealizationTree::is_inner_subtile_loop(FuncId host_func,
                                            const std::string &at_var,
                                            int pure_dim,
                                            int64_t full_dim_extent) const {
    const LoopLevelNode *at_loop = find_loop(host_func, 0, at_var);
    if (!at_loop || at_loop->is_rvar || at_loop->parent_loop_id < 0 || !at_loop->touches_pure_dim(pure_dim) ||
        at_loop->annotation == LoopAnnotation::Parallel || at_loop->annotation == LoopAnnotation::GPUBlock ||
        !is_dim_tiled_at_or_outside(host_func, at_var, pure_dim, full_dim_extent)) {
        return false;
    }
    const uint32_t dim_bit = uint32_t{1} << pure_dim;
    uint32_t inner_other = 0u, outer_other = 0u;
    for_each_descendant_loop(loops, *at_loop, [&](const LoopLevelNode &child) {
        if (!child.is_rvar) inner_other |= (child.origin_dim_mask & ~dim_bit);
        return true;
    });
    bool outer_tiled_same_dim = false;
    for_each_ancestor_loop(loops, at_loop->parent_loop_id, [&](const LoopLevelNode &parent_loop) {
        if (parent_loop.touches_pure_dim(pure_dim) &&
            is_dim_tiled_at_or_outside(host_func, parent_loop.var_name, pure_dim, full_dim_extent)) {
            outer_tiled_same_dim = true;
            return false;
        }
        if (!parent_loop.is_rvar) outer_other |= (parent_loop.origin_dim_mask & ~dim_bit);
        return true;
    });
    return outer_tiled_same_dim || (outer_other & ~inner_other) != 0u;
}

SubgraphFootprintPlan RealizationTree::compute_footprints(const FuncGraphInfo &dag,
                                                          const TraceReport *trace,
                                                          const ScheduleTree &tree,
                                                          const Subgraph &sg,
                                                          const HardwareProfile &hw) const {
    std::optional<RealizationTree> fallback_skel;
    const RealizationTree *rt_ptr = this;
    if (!tree_covers_subgraph_hosts(*this, dag, tree, sg)) {
        fallback_skel = build_loop_skeleton_tree(dag, trace, tree, sg);
        rt_ptr = &(*fallback_skel);
    }
    const RealizationTree &rt = *rt_ptr;

    SubgraphFootprintPlan plan;
    const FuncBitSet sg_mask = sg.member_mask();

    for (int f_idx : sg.func_indices) {
        const FuncNode *node_ptr = dag.node_at(f_idx);
        if (!node_ptr) continue;
        const FuncNode &node = *node_ptr;
        const FuncScheduleSpec *spec = tree.spec_for(node);
        PerFuncFootprint fp;
        fp.func_idx = f_idx;
        fp.root_host_idx = resolve_enclosing_root_host(dag, tree, f_idx, &rt.func_group_sink);
        if (spec) {
            std::tie(fp.tile_x, fp.tile_y) = infer_tile_xy(node, *spec);
            fp.req_box.resize(node.root_bounds.size(), 1);
            for (size_t d = 0; d < node.root_bounds.size(); ++d) {
                fp.req_box[d] = (std::max)(int64_t{1}, node.root_bounds[d].extent_est);
            }
            if (spec->placement == PlacementKind::ComputeRoot) {
                const auto tile_it = std::find_if(spec->stagings.begin(), spec->stagings.end(), [](const StagingSpec &vn) {
                    return vn.kind == StagingKind::SelfWrapRoot && vn.memory_type == MemoryType::Tile &&
                           !vn.anchor_func.empty() && !vn.compute_at_var.empty();
                });
                if (tile_it != spec->stagings.end()) {
                    const FuncId anchor_id = dag.find_node_index(tile_it->anchor_func);
                    if (anchor_id != kInvalidFuncId) {
                        fp.root_host_idx = resolve_enclosing_root_host(dag, tree, anchor_id, &rt.func_group_sink);
                    }
                    fp.req_tx = static_cast<uint64_t>((std::max)(1, tile_it->bx) * (std::max)(1, tile_it->reg_unroll_x) *
                                                      (std::max)(1, tile_it->unroll_outer));
                    fp.req_ty = static_cast<uint64_t>((std::max)(1, tile_it->by) * (std::max)(1, tile_it->reg_unroll_y));
                    if (!fp.req_box.empty()) fp.req_box[0] = static_cast<int64_t>(fp.req_tx);
                    if (fp.req_box.size() >= 2) fp.req_box[1] = static_cast<int64_t>(fp.req_ty);
                    for (size_t d = 2; d < fp.req_box.size(); ++d)
                        fp.req_box[d] = 1;
                } else {
                    fp.req_tx = fp.tile_x;
                    fp.req_ty = fp.tile_y;
                    if (!fp.req_box.empty()) fp.req_box[0] = static_cast<int64_t>(fp.tile_x);
                    if (fp.req_box.size() >= 2) fp.req_box[1] = static_cast<int64_t>(fp.tile_y);
                    if (!spec->stages.empty() && fp.req_box.size() >= 3) {
                        if (const StageInstanceNode *prim = rt.primary_instance(f_idx);
                            prim && !prim->outer_to_inner_loops.empty()) {
                            for (int lid : prim->outer_to_inner_loops) {
                                const LoopLevelNode &ln = rt.loops[static_cast<size_t>(lid)];
                                if (ln.annotation != LoopAnnotation::GPUBlock &&
                                    ln.annotation != LoopAnnotation::Parallel) {
                                    continue;
                                }
                                for (size_t d = 0; d < fp.req_box.size() && d < 32; ++d) {
                                    if (ln.touches_pure_dim(static_cast<int>(d))) {
                                        fp.req_box[d] = (std::min)(fp.req_box[d],
                                                                   inner_dim_extent_below_loop(rt.loops, ln, static_cast<int>(d)));
                                    }
                                }
                            }
                            fp.req_tx = static_cast<uint64_t>((std::max)(int64_t{1}, fp.req_box[0]));
                            if (fp.req_box.size() >= 2) {
                                fp.req_ty = static_cast<uint64_t>((std::max)(int64_t{1}, fp.req_box[1]));
                            }
                        }
                    }
                    plan.root_funcs.push_back(f_idx);
                }
            }
        }
        plan.by_func[f_idx] = std::move(fp);
    }

    for (auto rit = sg.func_indices.rbegin(); rit != sg.func_indices.rend(); ++rit) {
        const int f_idx = *rit;
        const auto fp_it = plan.by_func.find(f_idx);
        const FuncNode *node_ptr = dag.node_at(f_idx);
        const FuncScheduleSpec *spec = node_ptr ? tree.spec_for(*node_ptr) : nullptr;
        if (fp_it == plan.by_func.end() || !spec) continue;
        PerFuncFootprint &fp = fp_it->second;
        const FuncNode &node = *node_ptr;

        if (spec->placement == PlacementKind::ComputeRoot) {
            fp.recompute_rho = 1.0;
            fp.alloc_bytes = 0;
            continue;
        }

        ConsumerTileDemand demand = accumulate_consumer_tile_demands(node, spec, fp, tree, dag, sg_mask, plan);
        fp.req_tx = demand.req_tx;
        fp.req_ty = demand.req_ty;
        fp.req_box = std::move(demand.req_box);
        fp.max_cons_span_y = demand.max_span_y;

        if (spec->placement == PlacementKind::ComputeInline) {
            const auto wrap_it = std::find_if(spec->stagings.begin(), spec->stagings.end(),
                                              [](const StagingSpec &vn) { return vn.kind == StagingKind::WrapEdge; });
            if (wrap_it != spec->stagings.end()) {
                fp.recompute_rho = 1.0;
                fp.alloc_bytes = wrap_it->est_bytes;
                fp.active_l1_bytes = wrap_it->est_bytes;
                continue;
            }
            double inline_rho = demand.inline_rho_sum;
            if (trace && trace->trace_succeeded) {
                if (const auto tit = trace->func_summaries.find(node.name);
                    tit != trace->func_summaries.end() && tit->second.empirical_reuse_per_store > 1.0) {
                    inline_rho = (std::max)(inline_rho, tit->second.empirical_reuse_per_store);
                }
            }
            fp.recompute_rho = (std::max)(1.0, inline_rho);
            fp.alloc_bytes = 0;
            fp.active_l1_bytes = 0;
            continue;
        }

        const uint64_t w = dim_extent_u64(node, 0), h = dim_extent_u64(node, 1);
        const int nat_lanes = hw.simd.natural_lanes(primary_type(node));
        const HostTileAnchor host = resolve_host_tile_anchor(fp, tree, dag, plan);

        const uint64_t base_x = (std::max)(uint64_t{1}, (std::min)(w, host.tx));
        const uint64_t base_y = (std::max)(uint64_t{1}, (std::min)(h, host.ty));
        const double overlap_x =
            (base_x < w) ? static_cast<double>(base_x + (fp.req_tx > base_x ? fp.req_tx - base_x : 0ULL)) / static_cast<double>(base_x) : 1.0;
        const double overlap_y =
            (base_y < h) ? static_cast<double>(base_y + (fp.req_ty > base_y ? fp.req_ty - base_y : 0ULL)) / static_cast<double>(base_y) : 1.0;

        const std::string &alloc_anchor_var =
            (spec->placement == PlacementKind::StoreAtComputeAt) ? spec->store_at_var : spec->compute_at_var;
        const uint64_t eff_extra_ext = effective_unhoisted_extra_extent(rt, node, fp, host, alloc_anchor_var);
        const bool non_monotonic = trace && trace->trace_succeeded && trace->func_summaries.count(node.name) &&
                                   trace->func_summaries.at(node.name).has_non_monotonic_access;

        const FuncId anchor_id =
            !spec->compute_at_func.empty() ? dag.find_node_index(spec->compute_at_func) : kInvalidFuncId;
        const FuncNode *anchor_node = dag.node_at(anchor_id);
        populate_nested_footprint(
            rt, node, *spec, host, anchor_id, anchor_node, eff_extra_ext, overlap_x, overlap_y, non_monotonic, nat_lanes, fp);
    }
    return plan;
}

SubgraphFootprintPlan RealizationTree::compute_footprints(const ScheduleTree &tree,
                                                          const FuncGraphInfo &dag,
                                                          const TraceReport *trace,
                                                          const Subgraph &sg,
                                                          const HardwareProfile &hw) {
    RealizationTree skel = build_loop_skeleton_tree(dag, trace, tree, sg);
    return skel.compute_footprints(dag, trace, tree, sg, hw);
}

ScheduleQuery::ScheduleQuery(const FuncGraphInfo &dag,
                             const TraceReport *trace,
                             const ScheduleTree &tree,
                             const HardwareModel &hw_model,
                             const TuningConfig &tuning,
                             int subgraph_id)
    : dag_(dag), trace_(trace), tree_(tree), hw_model_(hw_model), tuning_(tuning), subgraph_id_(subgraph_id) {
}

const RealizationTree &ScheduleQuery::realization_tree() const {
    if (!realization_tree_.has_value()) {
        realization_tree_ = build_realization_tree_from_sim(
            dag_, trace_, tree_, hw_model_, tuning_, subgraph_id_, simulation());
    }
    return *realization_tree_;
}

const ScheduleSimulation &ScheduleQuery::simulation() const {
    if (!simulation_.has_value()) {
        simulation_ = simulate_schedule(dag_, trace_, tree_, hw_model_, subgraph_id_);
    }
    return *simulation_;
}

const SubgraphFootprintPlan &ScheduleQuery::footprints(const Subgraph &sg) const {
    auto it = footprints_by_sg_.find(sg.id);
    if (it == footprints_by_sg_.end()) {
        SubgraphFootprintPlan plan =
            (subgraph_id_ < 0 || subgraph_id_ == sg.id) ?
                realization_tree().compute_footprints(dag_, trace_, tree_, sg, hw_model_.raw_profile) :
                RealizationTree::compute_footprints(tree_, dag_, trace_, sg, hw_model_.raw_profile);
        it = footprints_by_sg_.emplace(sg.id, std::move(plan)).first;
    }
    return it->second;
}

const SubgraphFootprintPlan &ScheduleQuery::subgraph_footprints(int subgraph_id) const {
    const int eff_id = (subgraph_id >= 0) ? subgraph_id : subgraph_id_;
    if (eff_id >= 0) {
        Subgraph fallback_sg;
        if (const Subgraph *sg = resolve_subgraph(dag_, eff_id, &fallback_sg)) {
            return footprints(*sg);
        }
        auto it = footprints_by_sg_.find(eff_id);
        if (it == footprints_by_sg_.end()) {
            it = footprints_by_sg_.emplace(eff_id, SubgraphFootprintPlan{}).first;
        }
        return it->second;
    }
    Subgraph all_sg;
    all_sg.id = -1;
    all_sg.func_indices.resize(dag_.nodes.size());
    for (size_t i = 0; i < dag_.nodes.size(); ++i) {
        all_sg.func_indices[i] = static_cast<int>(i);
    }
    return footprints(all_sg);
}

FuncId ScheduleQuery::group_sink_of(FuncId f) const {
    const auto &sinks = realization_tree().func_group_sink;
    return (f >= 0 && static_cast<size_t>(f) < sinks.size()) ? sinks[static_cast<size_t>(f)] : kInvalidFuncId;
}

bool ScheduleQuery::has_anchored_children(FuncId f) const {
    return realization_tree().anchored_target_mask.test(f);
}

const std::vector<FuncId> &ScheduleQuery::anchored_children_of(FuncId f) const {
    static const std::vector<FuncId> kEmpty;
    const auto &ac = realization_tree().anchored_children;
    return (f >= 0 && static_cast<size_t>(f) < ac.size()) ? ac[static_cast<size_t>(f)] : kEmpty;
}

std::vector<ScopeEntry> ScheduleQuery::lca_scope_path(FuncId f) const {
    if (!dag_.node_at(f)) return {};
    const auto sites = collect_effective_read_sites(dag_, tree_, f);
    if (sites.empty()) return {};

    const ScheduleSimulation &sim = simulation();
    auto scope_of = [&](auto &self, FuncId fid, int st, int depth) -> std::vector<ScopeEntry> {
        const size_t cu = static_cast<size_t>(fid), su = static_cast<size_t>((std::max)(0, st));
        if (fid >= 0 && cu < sim.funcs.size() && !sim.funcs[cu].stages.empty() && su < sim.funcs[cu].scope_paths.size()) {
            return sim.funcs[cu].scope_paths[su];
        }
        const FuncNode *fn = dag_.node_at(fid);
        if (!fn) return {};
        const FuncScheduleSpec *sp = tree_.spec_for(*fn);
        std::vector<ScopeEntry> prefix;
        if (sp && !fn->is_output && depth < 32 &&
            (sp->placement == PlacementKind::ComputeAt || sp->placement == PlacementKind::StoreAtComputeAt) &&
            !sp->compute_at_func.empty()) {
            const FuncId host = dag_.find_node_index(sp->compute_at_func);
            if (const FuncNode *hn = (host != kInvalidFuncId && host != fid) ? dag_.node_at(host) : nullptr) {
                for (int hs = 0, nh = (std::max)(1, num_func_stages(*hn)); hs < nh; ++hs) {
                    const auto hp = self(self, host, hs, depth + 1);
                    auto vit = std::find_if(hp.begin(), hp.end(), [&](const ScopeEntry &se) {
                        return se.func_name == hn->name && se.var_name == sp->compute_at_var;
                    });
                    if (vit != hp.end()) {
                        prefix.assign(hp.begin(), vit + 1);
                        break;
                    }
                }
            }
        }
        return stage_scope_path(
            *fn, simulate_func_stage(*fn, trace_, sp ? *sp : FuncScheduleSpec{}, static_cast<int>(su)), prefix);
    };

    std::vector<std::vector<ScopeEntry>> paths;
    paths.reserve(sites.size());
    for (const auto &[c_idx, c_st] : sites) {
        const FuncNode *cnode = dag_.node_at(c_idx);
        if (!cnode || is_extern_func(*cnode) || c_st < 0) return {};
        paths.push_back(scope_of(scope_of, static_cast<FuncId>(c_idx), c_st, 0));
    }
    return longest_common_scope_prefix(paths);
}

void ScheduleQuery::invalidate_dirty_funcs(const FuncBitSet &dirty_funcs) {
    if (dirty_funcs.empty()) return;
    realization_tree_.reset();
    simulation_.reset();
    for (auto it = footprints_by_sg_.begin(); it != footprints_by_sg_.end();) {
        bool affected = (it->first < 0) ||
                        std::any_of(it->second.by_func.begin(), it->second.by_func.end(), [&](const auto &kv) {
                            return dirty_funcs.test(kv.first) || dirty_funcs.test(kv.second.root_host_idx) ||
                                   dirty_funcs.test(resolve_enclosing_root_host(dag_, tree_, kv.first));
                        });
        if (!affected) {
            if (const Subgraph *sg = resolve_subgraph(dag_, it->first, nullptr)) {
                affected = (sg->member_mask() & dirty_funcs).any();
            }
        }
        it = affected ? footprints_by_sg_.erase(it) : std::next(it);
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
