#include "schedule/RealizationTree.h"

#include "analysis/Dataflow.h"
#include "estimates/Estimates.h"
#include "search/FusionGroups.h"
#include "util/SaturatingMath.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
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

bool is_root_var_sentinel(const std::string &v) {
    return v == "root" || v == "__root";
}

bool is_gpu_loop_annotation(LoopAnnotation a) {
    return a == LoopAnnotation::GPUBlock || a == LoopAnnotation::GPUThread || a == LoopAnnotation::GPULane;
}

bool is_gpu_shared_mem_type(MemoryType mt) {
    return mt == MemoryType::GPUShared || mt == MemoryType::GPUSharedAsync;
}

template<typename Fn>
void for_each_ancestor_loop(const std::vector<LoopLevelNode> &loops, int start_lid, Fn &&fn) {
    int cur = start_lid;
    for (size_t guard = 0;
         cur >= 0 && static_cast<size_t>(cur) < loops.size() && guard < loops.size();
         ++guard) {
        const LoopLevelNode &anc_loop = loops[static_cast<size_t>(cur)];
        if (!fn(anc_loop)) break;
        cur = anc_loop.parent_loop_id;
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
    for_each_ancestor_loop(rt.loops, attach_loop_id, [&](const LoopLevelNode &anc_loop) {
        loop_chain.push_back(anc_loop.loop_id);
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
    return std::any_of(spec.stagings.begin(), spec.stagings.end(),
                       [](const StagingSpec &vn) { return is_gpu_shared_mem_type(vn.memory_type); });
}

std::vector<int64_t> default_node_box(const FuncNode &node) {
    std::vector<int64_t> box;
    box.reserve(node.root_bounds.size());
    for (const DimBound &db : node.root_bounds)
        box.push_back((std::max)(int64_t{1}, db.extent_est));
    return box;
}

bool staging_targets_consumer(const StagingSpec &vn,
                              const std::string &consumer_name,
                              FuncId group_sink,
                              const FuncGraphInfo &dag,
                              const std::vector<FuncId> &func_group_sink) {
    const FuncId anc_id = dag.find_node_index(vn.effective_anchor_func());
    const bool anc_in_group =
        anc_id != kInvalidFuncId && func_group_sink[static_cast<size_t>(anc_id)] == group_sink;
    if (vn.consumer_funcs.empty()) return anc_in_group;
    for (const std::string &cn : vn.consumer_funcs) {
        if (cn == consumer_name) return true;
        const FuncId cid = dag.find_node_index(cn);
        if (cid != kInvalidFuncId && func_group_sink[static_cast<size_t>(cid)] == kInlinedGroupSink && anc_in_group) {
            return true;
        }
    }
    return false;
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
        for (const StagingSpec &vn : fs->stagings) {
            record_anchor(vn.effective_anchor_func());
            record_anchor(vn.compute_with_peer_func);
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
        for (const StagingSpec &vn : fs->stagings) {
            if (!is_gpu_shared_mem_type(vn.memory_type)) continue;
            const FuncId anc_id = (vn.kind == StagingKind::SelfWrapRoot && vn.anchor_func.empty()) ?
                                      static_cast<FuncId>(i) :
                                      dag.find_node_index(vn.effective_anchor_func());
            if (anc_id != kInvalidFuncId && static_cast<size_t>(anc_id) < n) {
                const FuncId s = rt.func_group_sink[static_cast<size_t>(anc_id)];
                if (s >= 0 && sink_to_group_id[static_cast<size_t>(s)] >= 0) {
                    rt.groups[static_cast<size_t>(sink_to_group_id[static_cast<size_t>(s)])].uses_gpu = true;
                }
            }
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

                if (sim_ptr->valid) {
                    int prev_lid = -1;
                    for (int k = static_cast<int>(sim_ptr->inner_to_outer.size()) - 1; k >= 0; --k) {
                        const SimulatedLoop &sl = sim_ptr->inner_to_outer[static_cast<size_t>(k)];
                        gn.uses_gpu |= is_gpu_loop_annotation(sl.annotation);
                        LoopLevelNode ln;
                        ln.loop_id = static_cast<int>(rt.loops.size());
                        ln.owner_func = fid;
                        ln.stage_index = s;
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
                        loop_owner_instance.push_back(sn.instance_id);
                        prev_lid = ln.loop_id;
                        rt.loops.push_back(std::move(ln));
                    }
                    for (size_t pos = 0; pos < sn.outer_to_inner_loops.size(); ++pos) {
                        const int lid = sn.outer_to_inner_loops[pos];
                        rt.loops[static_cast<size_t>(lid)].role =
                            classify_loop_role(rt.loops, sn.outer_to_inner_loops, pos, stage_has_scan);
                    }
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

    struct StagingInstanceRef {
        int instance_id = -1;
        int staging_index = -1;
    };
    std::vector<std::vector<StagingInstanceRef>> func_staging_instances(n);

    for (size_t i = 0; i < n; ++i) {
        const FuncId pid = static_cast<FuncId>(i);
        const FuncNode &pnode = dag.nodes[i];
        const FuncScheduleSpec *pspec = tree.spec_for(pnode);
        if (!pspec || pspec->stagings.empty()) continue;

        for (size_t si = 0; si < pspec->stagings.size(); ++si) {
            const StagingSpec &vn = pspec->stagings[si];
            const bool is_root_virtual =
                (vn.kind == StagingKind::SelfWrapRoot || vn.kind == StagingKind::FactorReduction) &&
                vn.anchor_func.empty();
            const FuncId anc_id = is_root_virtual ? kInvalidFuncId : dag.find_node_index(vn.effective_anchor_func());
            const FuncId target_sink = (!is_root_virtual && anc_id != kInvalidFuncId && static_cast<size_t>(anc_id) < n) ?
                                           rt.func_group_sink[static_cast<size_t>(anc_id)] :
                                           rt.func_group_sink[i];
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
            vsn.group_sink = target_sink;

            if (!is_root_virtual && anc_id != kInvalidFuncId) {
                vsn.attach_loop_id = find_host_loop_id(rt, func_stage_instances, anc_id, vn.compute_at_var);
                vsn.store_loop_id = is_root_var_sentinel(vn.store_at_var) ? -1 :
                                    !vn.store_at_var.empty() ?
                                                                            find_host_loop_id(rt, func_stage_instances, anc_id, vn.store_at_var) :
                                                                            vsn.attach_loop_id;
            }
            vsn.active_scope = (vsn.attach_loop_id >= 0) ?
                                   derive_attached_scope(rt, loop_owner_instance, vsn.attach_loop_id) :
                                   ExecutionScope::Device;

            if (!is_root_virtual && anc_id != kInvalidFuncId && !vn.compute_at_var.empty()) {
                if (const FuncNode *anc_node = dag.node_at(anc_id)) {
                    if (const FuncScheduleSpec *anc_spec = tree.spec_for(*anc_node)) {
                        vsn.compute_box = required_producer_box_at(dag, trace, pnode, *anc_node, *anc_spec, vn.compute_at_var);
                    }
                }
            }
            if (vsn.compute_box.empty()) {
                vsn.compute_box = default_node_box(pnode);
                for (const BoundExtentSpec &be : vn.bound_extents) {
                    for (size_t d = 0; d < pnode.root_bounds.size() && d < vsn.compute_box.size(); ++d) {
                        if (pnode.root_bounds[d].var == be.dim_var && be.extent >= 1) {
                            vsn.compute_box[d] = (std::min)(vsn.compute_box[d], static_cast<int64_t>(be.extent));
                            break;
                        }
                    }
                }
            }

            vsn.alloc_bytes = (vn.est_bytes > 0) ? vn.est_bytes : compute_box_bytes(pnode, vsn.compute_box);
            vsn.active_tier_bytes = vsn.alloc_bytes;

            MemoryType eff_mem = vn.memory_type;
            if (vn.kind == StagingKind::SelfWrapRoot && eff_mem == MemoryType::Auto) {
                eff_mem = gn.uses_gpu ? MemoryType::GPUShared : MemoryType::Stack;
            }
            vsn.memory_tier = resolve_memory_tier(
                eff_mem, is_root_virtual && vn.kind != StagingKind::SelfWrapRoot,
                gn.uses_gpu, vsn.alloc_bytes, l1_budget, l2_budget);

            if (gn.uses_gpu || is_gpu_shared_mem_type(eff_mem)) {
                gn.uses_gpu = true;
                vsn.gpu_threads = compute_virtual_gpu_threads(vn, pnode, is_root_virtual);
            }

            if (gn.uses_gpu && vsn.alloc_bytes > 0 &&
                (vn.kind == StagingKind::SplitCone || (vn.kind == StagingKind::SelfWrapRoot && !is_root_virtual)) &&
                (is_gpu_shared_mem_type(eff_mem) || (vn.kind == StagingKind::SelfWrapRoot && eff_mem == MemoryType::Tile))) {
                const int birth = (anc_id != kInvalidFuncId) ? static_cast<int>(anc_id) : static_cast<int>(pid);
                const int death = compute_gpu_shared_death_step(dag, tree, static_cast<int>(target_sink), birth, {{birth, 0}});
                rt.gpu_shared_arena.reserve(static_cast<int>(target_sink), birth, death, vsn.alloc_bytes);
            }

            if (vsn.attach_loop_id >= 0) {
                rt.loops[static_cast<size_t>(vsn.attach_loop_id)].compute_at_instances.push_back(vsn.instance_id);
            }
            func_staging_instances[i].push_back({vsn.instance_id, static_cast<int>(si)});
            gn.stage_instances.push_back(vsn.instance_id);
            rt.instances.push_back(std::move(vsn));
        }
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
                const StagingSpec *matched_vn = nullptr;
                if (prod_spec && static_cast<size_t>(eff.producer_idx) < n) {
                    for (const StagingInstanceRef &sref : func_staging_instances[static_cast<size_t>(eff.producer_idx)]) {
                        const StageInstanceNode &cand_sn = rt.instances[static_cast<size_t>(sref.instance_id)];
                        if (cand_sn.group_sink != gn.sink_func) continue;
                        const StagingSpec &vn = prod_spec->stagings[static_cast<size_t>(sref.staging_index)];
                        if (eff.via_split_cone && vn.kind == StagingKind::SplitCone &&
                            staging_targets_consumer(vn, cons_node.name, gn.sink_func, dag, rt.func_group_sink)) {
                            staging_sn = &cand_sn;
                            matched_vn = &vn;
                            break;
                        }
                        if (!eff.via_split_cone && vn.kind == StagingKind::WrapEdge &&
                            staging_targets_consumer(vn, cons_node.name, gn.sink_func, dag, rt.func_group_sink)) {
                            staging_sn = &cand_sn;
                            matched_vn = &vn;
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
                if (matched_vn && matched_vn->effective_anchor_func() == cons_node.name && !matched_vn->compute_at_var.empty()) {
                    direct_at_var = matched_vn->compute_at_var;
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
    if (!at_loop) return false;

    bool touched = false, single_dim_tiled = false;
    for_each_ancestor_loop(loops, at_loop->loop_id, [&](const LoopLevelNode &anc_loop) {
        if (anc_loop.touches_pure_dim(pure_dim)) {
            touched = true;
            if (anc_loop.origin_dim == pure_dim && anc_loop.step_extent < full_dim_extent) {
                single_dim_tiled = true;
                return false;
            }
        }
        return true;
    });
    if (single_dim_tiled) return true;
    if (!touched) return false;

    int64_t inner_extent = 1;
    for_each_descendant_loop(loops, *at_loop, [&](const LoopLevelNode &child) {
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
    return inner_extent < full_dim_extent;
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
    for_each_ancestor_loop(loops, at_loop->parent_loop_id, [&](const LoopLevelNode &anc_loop) {
        if (anc_loop.touches_pure_dim(pure_dim) &&
            is_dim_tiled_at_or_outside(host_func, anc_loop.var_name, pure_dim, full_dim_extent)) {
            outer_tiled_same_dim = true;
            return false;
        }
        if (!anc_loop.is_rvar) outer_other |= (anc_loop.origin_dim_mask & ~dim_bit);
        return true;
    });
    return outer_tiled_same_dim || (outer_other & ~inner_other) != 0u;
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
        static const TraceReport kEmptyTrace{};
        it = footprints_by_sg_.emplace(
                                  sg.id, compute_subgraph_footprints(tree_, dag_, trace_ ? *trace_ : kEmptyTrace, sg, hw_model_.raw_profile))
                 .first;
    }
    return it->second;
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
        bool affected = std::any_of(it->second.by_func.begin(), it->second.by_func.end(), [&](const auto &kv) {
            return dirty_funcs.test(kv.first) || dirty_funcs.test(kv.second.root_host_idx) ||
                   dirty_funcs.test(resolve_root_host_index(kv.first, tree_, dag_));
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
