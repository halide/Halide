#include "search/Pruner.h"

#include "ASLog.h"
#include "analysis/Dataflow.h"
#include "estimates/CostAlgebra.h"
#include "estimates/Footprint.h"
#include "search/Capacity.h"
#include "synthesis/Candidates.h"
#include "util/FnvHash.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Checks that all subgraph Func indices are valid, present in `candidate`, and do not inline
// output, extern, or multi-stage update Funcs.
std::optional<CapacityViolation> validate_subgraph_specs(const ScheduleTree &candidate,
                                                         const FuncGraphInfo &dag,
                                                         const Subgraph &sg) {
    for (int f_idx : sg.func_indices) {
        const FuncNode *node_ptr = dag.node_at(f_idx);
        if (node_ptr == nullptr) {
            return CapacityViolation{
                RejectKind::InvalidSubgraph, kInvalidFuncId, 0, 0, "Invalid Func index in subgraph"};
        }
        const FuncNode &node = *node_ptr;
        const FuncScheduleSpec *spec = candidate.spec_for(node);
        if (!spec) {
            return CapacityViolation{
                RejectKind::InvalidSubgraph, static_cast<FuncId>(f_idx), 0, 0,
                "Missing FuncScheduleSpec for '" + node.name + "'"};
        }
        if (spec->placement == PlacementKind::ComputeInline &&
            (node.is_output || node.is_extern || node.stages.size() > 1)) {
            return CapacityViolation{
                RejectKind::IllegalInline, static_cast<FuncId>(f_idx), 0, 0,
                "Illegal ComputeInline on output, extern, or update Func '" + node.name + "'"};
        }
    }
    return std::nullopt;
}

double compute_onchip_traffic_ns(const SubgraphCostBreakdown &bd, const HardwareModel &hw_model) {
    const CostModelParams &c = hw_model.costs;
    return bd.total.l1_or_shared_bytes / (std::max)(1e-3, c.l1_bw_bytes_per_ns) +
           bd.total.l2_bytes / (std::max)(1e-3, c.l2_bw_bytes_per_ns) +
           bd.total.scalar_and_gather_ops / (std::max)(1e-3, c.sustained_alu_ops_per_ns);
}

void evaluate_subgraph_roofline_and_traffic(ScheduleTree &candidate,
                                            const FuncGraphInfo &dag,
                                            const TraceReport &trace,
                                            const Subgraph &sg,
                                            const SubgraphFootprintPlan &plan,
                                            const HardwareModel &hw_model,
                                            const PrunerConfig &ptune,
                                            PruneDecision *decision) {
    const SubgraphCostBreakdown bd = evaluate_subgraph_cost_breakdown(
        candidate, dag, trace, sg, plan, hw_model, ptune, /*annotate_candidate=*/true);
    decision->roofline_lower_bound_ns = bd.roofline_ns;
    decision->onchip_traffic_ns = compute_onchip_traffic_ns(bd, hw_model);
}

bool matches_var_token(const std::string &dim_var, const std::string &name) {
    if (dim_var == name) {
        return true;
    }
    if (dim_var.size() > name.size() &&
        dim_var[dim_var.size() - name.size() - 1] == '.' &&
        dim_var.compare(dim_var.size() - name.size(), name.size(), name) == 0) {
        return true;
    }
    if (name.size() > dim_var.size() &&
        name[name.size() - dim_var.size() - 1] == '.' &&
        name.compare(name.size() - dim_var.size(), dim_var.size(), dim_var) == 0) {
        return true;
    }
    return false;
}

int32_t resolve_pure_dim_ordinal(const FuncNode *node, const std::string &var_name) {
    if (var_name.empty()) {
        return -1;
    }
    if (var_name == "__root") {
        return -2;
    }
    if (var_name == "__outermost") {
        return -3;
    }
    if (var_name.size() >= 2 && var_name[0] == '$' &&
        std::isdigit(static_cast<unsigned char>(var_name[1]))) {
        return std::atoi(var_name.c_str() + 1);
    }
    if (node != nullptr) {
        for (size_t d = 0; d < node->pure_args.size(); ++d) {
            if (matches_var_token(node->pure_args[d], var_name)) {
                return static_cast<int32_t>(d);
            }
        }
        for (size_t d = 0; d < node->root_bounds.size(); ++d) {
            if (matches_var_token(node->root_bounds[d].var, var_name)) {
                return static_cast<int32_t>(d);
            }
        }
    }
    return -4;
}

const StageScheduleSpec *primary_host_stage(const FuncScheduleSpec &spec) {
    for (const StageScheduleSpec &st : spec.stages) {
        if (st.stage_index == 0) {
            return &st;
        }
    }
    return spec.stages.empty() ? nullptr : &spec.stages.front();
}

int32_t resolve_host_loop_ordinal(const ScheduleTree &cand,
                                  const FuncGraphInfo &dag,
                                  FuncId host_idx,
                                  const std::string &var_name) {
    if (var_name.empty()) {
        return -1;
    }
    if (var_name == "__root") {
        return -2;
    }
    if (var_name == "__outermost") {
        return -3;
    }
    const FuncNode *host_node = dag.node_at(host_idx);
    const FuncScheduleSpec *host_spec =
        host_node != nullptr ? cand.spec_for(*host_node) : cand.spec_at(host_idx);
    if (host_spec != nullptr) {
        if (const StageScheduleSpec *st0 = primary_host_stage(*host_spec)) {
            for (size_t k = 0; k < st0->reorder_vars.size(); ++k) {
                if (matches_var_token(st0->reorder_vars[k], var_name)) {
                    return static_cast<int32_t>(k);
                }
            }
            for (size_t k = 0; k < st0->fuses.size(); ++k) {
                if (matches_var_token(st0->fuses[k].fused_var, var_name)) {
                    return 1000 + static_cast<int32_t>(k);
                }
            }
            for (size_t k = 0; k < st0->splits.size(); ++k) {
                if (matches_var_token(st0->splits[k].inner_var, var_name)) {
                    return 2000 + static_cast<int32_t>(2 * k);
                }
                if (matches_var_token(st0->splits[k].outer_var, var_name)) {
                    return 2000 + static_cast<int32_t>(2 * k + 1);
                }
            }
        }
    }
    const int32_t pure_ord = resolve_pure_dim_ordinal(host_node, var_name);
    return pure_ord >= 0 ? (3000 + pure_ord) : -4;
}

int32_t lookup_stage_var_ordinal(const std::vector<std::pair<std::string, int32_t>> &ordinals,
                                 const std::string &var_name) {
    if (var_name.empty()) {
        return -1;
    }
    if (var_name == "__root") {
        return -2;
    }
    if (var_name == "__outermost") {
        return -3;
    }
    if (var_name.size() >= 3 && var_name[0] == '$' && var_name[1] == 'r' &&
        std::isdigit(static_cast<unsigned char>(var_name[2]))) {
        return 100 + std::atoi(var_name.c_str() + 2);
    }
    if (var_name.size() >= 2 && var_name[0] == '$' &&
        std::isdigit(static_cast<unsigned char>(var_name[1]))) {
        return std::atoi(var_name.c_str() + 1);
    }
    for (size_t i = ordinals.size(); i > 0; --i) {
        if (ordinals[i - 1].first == var_name) {
            return ordinals[i - 1].second;
        }
    }
    for (size_t i = ordinals.size(); i > 0; --i) {
        if (matches_var_token(ordinals[i - 1].first, var_name)) {
            return ordinals[i - 1].second;
        }
    }
    return -4;
}

void mix_stage_name_free(Fnv1a64 &h,
                         const FuncGraphInfo &dag,
                         const FuncNode *node,
                         const StageScheduleSpec &st) {
    std::vector<std::pair<std::string, int32_t>> ordinals;
    const StageAnalysis *sa = node != nullptr ? find_stage_analysis(*node, st.stage_index) : nullptr;
    if (sa != nullptr) {
        for (size_t d = 0; d < sa->pure_dims.size(); ++d) {
            ordinals.emplace_back(sa->pure_dims[d].var, static_cast<int32_t>(d));
        }
        for (size_t r = 0; r < sa->rvars.size(); ++r) {
            ordinals.emplace_back(sa->rvars[r].var, 100 + static_cast<int32_t>(r));
        }
    } else if (node != nullptr) {
        for (size_t d = 0; d < node->pure_args.size(); ++d) {
            ordinals.emplace_back(node->pure_args[d], static_cast<int32_t>(d));
        }
    }

    h.mix_i32(st.stage_index);
    h.mix_bool(st.use_atomic);
    h.mix_bool(st.allow_race_conditions);

    h.mix_u64(static_cast<uint64_t>(st.splits.size()));
    for (size_t s_i = 0; s_i < st.splits.size(); ++s_i) {
        const SplitDirective &sp = st.splits[s_i];
        h.mix_i32(lookup_stage_var_ordinal(ordinals, sp.old_var));
        h.mix_i32(sp.factor);
        h.mix_i32(static_cast<int32_t>(sp.tail));
        h.mix_bool(sp.is_rvar);
        h.mix_i32(static_cast<int32_t>(sp.symbolic_kind));
        h.mix_i64(sp.min_work_units);
        h.mix_i32(sp.target_tasks);
        ordinals.emplace_back(sp.outer_var, 1000 + static_cast<int32_t>(2 * s_i));
        ordinals.emplace_back(sp.inner_var, 1000 + static_cast<int32_t>(2 * s_i + 1));
    }

    h.mix_u64(static_cast<uint64_t>(st.fuses.size()));
    for (size_t f_i = 0; f_i < st.fuses.size(); ++f_i) {
        const FuseDirective &fu = st.fuses[f_i];
        h.mix_i32(lookup_stage_var_ordinal(ordinals, fu.var1));
        h.mix_i32(lookup_stage_var_ordinal(ordinals, fu.var2));
        ordinals.emplace_back(fu.fused_var, 2000 + static_cast<int32_t>(f_i));
    }

    h.mix_u64(static_cast<uint64_t>(st.reorder_vars.size()));
    for (const std::string &rv : st.reorder_vars) {
        h.mix_i32(lookup_stage_var_ordinal(ordinals, rv));
    }

    h.mix_u64(static_cast<uint64_t>(st.bindings.size()));
    for (const LoopBinding &lb : st.bindings) {
        h.mix_i32(lookup_stage_var_ordinal(ordinals, lb.var));
        h.mix_i32(static_cast<int32_t>(lb.annotation));
        h.mix_bool(lb.is_rvar);
        h.mix_i32(static_cast<int32_t>(lb.partition));
    }

    h.mix_u64(static_cast<uint64_t>(st.prefetches.size()));
    for (const PrefetchSpec &pf : st.prefetches) {
        h.mix_i32(pf.target_func.empty() ? kInvalidFuncId : dag.find_node_index(pf.target_func));
        h.mix_i32(lookup_stage_var_ordinal(ordinals, pf.at_var));
        h.mix_i32(lookup_stage_var_ordinal(ordinals, pf.from_var));
        h.mix_i32(pf.offset);
    }

    h.mix_bool(st.rfactor.enabled);
    if (st.rfactor.enabled) {
        h.mix_i32(lookup_stage_var_ordinal(ordinals, st.rfactor.rvar_name));
        h.mix_i32(st.rfactor.factor);
        h.mix_bool(st.rfactor.vectorize_intermediate);
    }

    h.mix_u64(static_cast<uint64_t>(st.target_directives.size()));
    for (const TargetDirective &td : st.target_directives) {
        h.mix_i32(static_cast<int32_t>(td.kind));
        h.mix_i32(td.int_value);
        h.mix_i32(lookup_stage_var_ordinal(ordinals, td.var_name));
    }
}

int32_t resolve_param_ordinal(const FuncGraphInfo &dag, const std::string &param_name) {
    if (param_name.empty()) {
        return -1;
    }
    for (size_t i = 0; i < dag.inferred_args.size(); ++i) {
        if (dag.inferred_args[i].name == param_name) {
            return static_cast<int32_t>(i);
        }
    }
    return -2;
}

void mix_staging_spec_name_free(Fnv1a64 &h,
                                const ScheduleTree &cand,
                                const FuncGraphInfo &dag,
                                const FuncNode *node,
                                const StagingSpec &vn) {
    const std::string eff_anchor = vn.effective_anchor_func();
    const FuncId anchor_idx =
        eff_anchor.empty() ? kInvalidFuncId : dag.find_node_index(eff_anchor);
    h.mix_i32(static_cast<int32_t>(vn.kind));
    h.mix_i32(static_cast<int32_t>(vn.memory_type));
    h.mix_bool(vn.hoist_storage);
    h.mix_i32(vn.stage_index);
    h.mix_i32(vn.bx);
    h.mix_i32(vn.by);
    h.mix_i32(vn.vec_lanes);
    h.mix_i32(vn.unroll_outer);
    h.mix_i32(vn.align_modulus);
    h.mix_bool(vn.stage_loads_in_registers);
    h.mix_i32(vn.reg_vec_lanes);
    h.mix_i32(vn.reg_unroll_x);
    h.mix_i32(vn.reg_unroll_y);
    h.mix_i32(vn.scatter_dim);
    h.mix_i32(vn.scatter_x_tile);
    h.mix_i32(anchor_idx);
    h.mix_i32(resolve_host_loop_ordinal(cand, dag, anchor_idx, vn.compute_at_var));
    h.mix_i32(resolve_host_loop_ordinal(cand, dag, anchor_idx, vn.store_at_var));
    h.mix_i32(resolve_host_loop_ordinal(cand, dag, anchor_idx, vn.reg_compute_at_var));
    h.mix_i32(vn.compute_with_peer_func.empty() ?
                  kInvalidFuncId :
                  dag.find_node_index(vn.compute_with_peer_func));
    std::vector<FuncId> consumer_ids;
    consumer_ids.reserve(vn.consumer_funcs.size());
    for (const std::string &cf : vn.consumer_funcs) {
        consumer_ids.push_back(dag.find_node_index(cf));
    }
    std::sort(consumer_ids.begin(), consumer_ids.end());
    h.mix_u64(static_cast<uint64_t>(consumer_ids.size()));
    for (FuncId cid : consumer_ids) {
        h.mix_i32(cid);
    }
    h.mix_u64(static_cast<uint64_t>(vn.bound_extents.size()));
    for (const BoundExtentSpec &be : vn.bound_extents) {
        h.mix_i32(resolve_pure_dim_ordinal(node, be.dim_var));
        h.mix_i32(be.extent);
        h.mix_bool(be.storage_only);
    }
    h.mix_u64(static_cast<uint64_t>(vn.wrapper_stages.size()));
    for (const StageScheduleSpec &wst : vn.wrapper_stages) {
        mix_stage_name_free(h, dag, node, wst);
    }
    h.mix_u64(static_cast<uint64_t>(vn.nested_stagings.size()));
    for (const StagingSpec &child : vn.nested_stagings) {
        mix_staging_spec_name_free(h, cand, dag, node, child);
    }
}

void mix_func_spec_name_free(Fnv1a64 &h,
                             const ScheduleTree &cand,
                             const FuncGraphInfo &dag,
                             int func_idx) {
    h.mix_i32(func_idx);
    const FuncNode *node = dag.node_at(func_idx);
    const FuncScheduleSpec *spec =
        node != nullptr ? cand.spec_for(*node) : cand.spec_at(func_idx);
    h.mix_bool(spec != nullptr);
    if (spec == nullptr) {
        return;
    }

    h.mix_i32(static_cast<int32_t>(spec->placement));
    h.mix_i32(static_cast<int32_t>(spec->memory_type));
    h.mix_bool(spec->hoist_storage);
    h.mix_bool(spec->async_producer);
    h.mix_bool(spec->never_partition_all);
    h.mix_i32(resolve_pure_dim_ordinal(node, spec->align_dim_var));
    h.mix_i32(spec->align_modulus);

    h.mix_u64(static_cast<uint64_t>(spec->storage_order.size()));
    for (const std::string &sv : spec->storage_order) {
        h.mix_i32(resolve_pure_dim_ordinal(node, sv));
    }

    h.mix_u64(static_cast<uint64_t>(spec->bound_extents.size()));
    for (const BoundExtentSpec &be : spec->bound_extents) {
        h.mix_i32(resolve_pure_dim_ordinal(node, be.dim_var));
        h.mix_i32(be.extent);
        h.mix_bool(be.storage_only);
    }

    h.mix_bool(spec->fold_storage.has_value());
    if (spec->fold_storage.has_value()) {
        h.mix_i32(resolve_pure_dim_ordinal(node, spec->fold_storage->dim_var));
        h.mix_i32(spec->fold_storage->factor);
        h.mix_bool(spec->fold_storage->fold_forward);
    }

    h.mix_i32(spec->tile_x);
    h.mix_i32(spec->tile_y);
    h.mix_u64(static_cast<uint64_t>(spec->tile_extents.size()));
    for (int tile_ext : spec->tile_extents) {
        h.mix_i32(tile_ext);
    }
    h.mix_i32(spec->unroll_factor);

    const FuncId ca_idx =
        spec->compute_at_func.empty() ? kInvalidFuncId : dag.find_node_index(spec->compute_at_func);
    const FuncId sa_idx =
        spec->store_at_func.empty() ? kInvalidFuncId : dag.find_node_index(spec->store_at_func);
    const FuncId cw_idx =
        spec->compute_with_func.empty() ? kInvalidFuncId : dag.find_node_index(spec->compute_with_func);
    h.mix_i32(ca_idx);
    h.mix_i32(resolve_host_loop_ordinal(cand, dag, ca_idx, spec->compute_at_var));
    h.mix_i32(sa_idx);
    h.mix_i32(resolve_host_loop_ordinal(cand, dag, sa_idx, spec->store_at_var));
    h.mix_i32(cw_idx);
    h.mix_i32(resolve_host_loop_ordinal(cand, dag, cw_idx, spec->compute_with_var));
    h.mix_i32(static_cast<int32_t>(spec->compute_with_align));

    h.mix_u64(static_cast<uint64_t>(spec->target_directives.size()));
    for (const TargetDirective &td : spec->target_directives) {
        h.mix_i32(static_cast<int32_t>(td.kind));
        h.mix_i32(td.int_value);
        h.mix_i32(resolve_pure_dim_ordinal(node, td.var_name));
    }

    h.mix_u64(static_cast<uint64_t>(spec->stagings.size()));
    for (const StagingSpec &vn : spec->stagings) {
        mix_staging_spec_name_free(h, cand, dag, node, vn);
    }

    h.mix_u64(static_cast<uint64_t>(spec->stage_specializations.size()));
    for (const StageSpecialization &ss : spec->stage_specializations) {
        h.mix_i32(ss.stage_index);
        h.mix_u64(static_cast<uint64_t>(ss.guards.size()));
        for (const GuardAtom &ga : ss.guards) {
            h.mix_i32(static_cast<int32_t>(ga.kind));
            h.mix_i32(resolve_param_ordinal(dag, ga.param_name));
            h.mix_i32(ga.dim_index);
            h.mix_i64(ga.min_val);
            h.mix_i64(ga.value);
            h.mix_bool(ga.check_min_modulus);
        }
        h.mix_bool(ss.stage_override.has_value());
        if (ss.stage_override.has_value()) {
            mix_stage_name_free(h, dag, node, *ss.stage_override);
        }
    }

    h.mix_u64(static_cast<uint64_t>(spec->stages.size()));
    for (const StageScheduleSpec &st : spec->stages) {
        mix_stage_name_free(h, dag, node, st);
    }
}

}  // namespace

uint64_t compute_name_free_schedule_hash(const ScheduleTree &cand,
                                         const FuncGraphInfo &dag,
                                         const Subgraph *sg) {
    Fnv1a64 h;
    if (sg != nullptr && !sg->func_indices.empty()) {
        h.mix_u64(static_cast<uint64_t>(sg->func_indices.size()));
        for (int func_idx : sg->func_indices) {
            mix_func_spec_name_free(h, cand, dag, func_idx);
        }
    } else {
        h.mix_u64(static_cast<uint64_t>(dag.nodes.size()));
        for (size_t i = 0; i < dag.nodes.size(); ++i) {
            mix_func_spec_name_free(h, cand, dag, static_cast<int>(i));
        }
    }
    return h.state;
}

bool is_hard_reject(RejectKind kind) {
    switch (kind) {
    case RejectKind::IllegalInline:
    case RejectKind::GpuThreads:
    case RejectKind::GpuSharedMemory:
    case RejectKind::MemoryLimit:
        return true;
    default:
        return false;
    }
}

PruneDecision evaluate_and_prune_subgraph(ScheduleTree &candidate,
                                          const FuncGraphInfo &dag,
                                          const TraceReport &trace,
                                          int subgraph_id,
                                          const HardwareModel &hw_model,
                                          uint64_t memory_limit_bytes,
                                          const TuningConfig &tuning) {
    PruneDecision decision;
    auto reject = [&](CapacityViolation &&violation) {
        decision.feasible = false;
        decision.reject_kind = violation.kind;
        decision.reject_reason = std::move(violation.reason);
        return decision;
    };
    Subgraph fallback_sg;
    const Subgraph *sg = resolve_subgraph(dag, subgraph_id, &fallback_sg);
    if (!sg || sg->func_indices.empty()) {
        return decision;
    }

    if (auto spec_err = validate_subgraph_specs(candidate, dag, *sg)) {
        return reject(std::move(*spec_err));
    }

    const HardwareProfile &hw = hw_model.raw_profile;
    SubgraphFootprintPlan plan = compute_subgraph_footprints(candidate, dag, trace, *sg, hw);
    const PrunerConfig &ptune = tuning.pruner;

    // Pre-populate L1, L2, TLB, and Roofline annotations so rejected candidates still carry
    // complete diagnostic metrics for soft-bound fallback ranking without structural mutation.
    annotate_subgraph_capacity_metrics(candidate, dag, *sg, plan, hw_model, tuning);
    evaluate_subgraph_roofline_and_traffic(
        candidate, dag, trace, *sg, plan, hw_model, ptune, &decision);

    auto violation = check_subgraph_capacities(
        candidate, dag, *sg, plan, hw_model, memory_limit_bytes, tuning);
    if (!violation.has_value()) {
        demote_oversized_stack_allocations(candidate, dag, *sg, plan, hw_model, tuning);
        decision.feasible = true;
        return decision;
    }

    if (violation->kind != RejectKind::TlbThrashing) {
        return reject(std::move(*violation));
    }

    // Run TLB repair and post-repair verification on a working copy so a candidate that fails
    // after repair is never left mutated when later reused by the soft-bound fallback.
    ScheduleTree working = candidate;
    SubgraphFootprintPlan working_plan = plan;
    bool tlb_repaired = false;
    if (auto rep_violation = try_repair_subgraph_tlb_pages(
            working, dag, *sg, working_plan, trace, hw_model, &tlb_repaired, ptune)) {
        return reject(std::move(*rep_violation));
    }

    if (auto post_violation = check_subgraph_capacities(
            working, dag, *sg, working_plan, hw_model, memory_limit_bytes, tuning)) {
        return reject(std::move(*post_violation));
    }

    demote_oversized_stack_allocations(working, dag, *sg, working_plan, hw_model, tuning);
    annotate_subgraph_capacity_metrics(working, dag, *sg, working_plan, hw_model, tuning);
    evaluate_subgraph_roofline_and_traffic(
        working, dag, trace, *sg, working_plan, hw_model, ptune, &decision);
    candidate = std::move(working);
    decision.repaired_tlb = tlb_repaired;
    decision.feasible = true;
    return decision;
}

PruneDecision evaluate_and_prune_subgraph(ScheduleTree &candidate,
                                          const FuncGraphInfo &dag,
                                          const TraceReport &trace,
                                          int subgraph_id,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          uint64_t memory_limit_bytes,
                                          const TuningConfig &tuning) {
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    return evaluate_and_prune_subgraph(
        candidate, dag, trace, subgraph_id, hw_model, memory_limit_bytes, tuning);
}

namespace {

struct DiversitySignature {
    std::string coarse_archetype;
    std::string fine_signature;
};

struct SubgraphPlacementSummary {
    int num_inline = 0;
    int num_sliding_window = 0;
    int num_tile_2d = 0;
    int num_strip_1d = 0;
    int num_internal_root = 0;
    int num_gpu_shared = 0;
    int num_gpu_reg = 0;
    int num_shared_in = 0;
    int num_async_in = 0;
    bool has_reg_in = false;
    int max_reg_unroll = 1;
    bool has_rfactor = false;
    bool has_atomic = false;
    bool has_compute_with = false;
    bool has_tensor_tile = false;
    bool has_gpu_lanes = false;
    bool has_matrix_tile = false;
    bool has_self_wrap = false;
    bool has_split_cone = false;
    bool has_sme_streaming = false;
    bool sink_has_2d_tile = false;
    bool sink_has_x_tile = false;
    bool sink_has_unroll = false;
    bool sink_has_inner_perm = false;
    bool sink_has_phase_y = false;
};

// Maps subgraph placement counts into a coarse strategy archetype name before RDom/fusion suffixes.
std::string classify_base_coarse_archetype(const SubgraphPlacementSummary &s,
                                           bool is_gpu,
                                           const PrunerConfig &ptune) {
    if (is_gpu) {
        if (s.num_internal_root > 0) {
            if (s.num_gpu_shared >= ptune.multi_kernel_shared_min_buffers) {
                if (s.num_gpu_shared > s.num_internal_root) {
                    return s.num_gpu_reg > 0 ?
                               "gpu_multi_kernel_deep_shared_reg" :
                               "gpu_multi_kernel_deep_shared";
                }
                return "gpu_multi_kernel_shared";
            }
            if (s.num_shared_in >= ptune.multi_kernel_shared_min_buffers) {
                return s.has_reg_in ? "gpu_multi_kernel_reg_in" : "gpu_multi_kernel_sh_in";
            }
            if (s.num_inline > s.num_internal_root) {
                return "gpu_multi_kernel_inline";
            }
            return "gpu_multi_kernel";
        }
        if (s.num_gpu_shared == 1) {
            return "gpu_shared_hub_fused";
        }
        if (s.num_gpu_shared > 1) {
            return (s.num_inline >= s.num_gpu_shared * 2) ?
                       "gpu_shared_compact_fused" :
                       "gpu_shared_fused";
        }
        if (s.num_tile_2d + s.num_strip_1d + s.num_sliding_window > 0) {
            return "gpu_local_fused";
        }
        if (s.num_inline > 0) {
            return "gpu_inline_fused";
        }
        return s.sink_has_unroll ? "gpu_single_unrolled" : "gpu_single_base";
    }

    if (s.num_sliding_window > 0) {
        return s.sink_has_x_tile ? "cpu_tile_2d_sliding" : "cpu_sliding_window";
    }
    if (s.num_tile_2d > 0) {
        return "cpu_tile_fused_2d";
    }
    if (s.num_strip_1d > 0) {
        return "cpu_strip_fused_1d";
    }
    if (s.num_internal_root > 0) {
        return "cpu_conservative_root";
    }
    if (s.num_inline > 0) {
        return "cpu_all_inline";
    }
    if (s.sink_has_2d_tile) {
        return s.sink_has_unroll ? "cpu_single_2d_unrolled" : "cpu_single_2d";
    }
    return "cpu_single_1d";
}

// Computes coarse strategy archetype and fine per-Func placement signature for diversity-aware
// candidate selection. Pure function.
DiversitySignature compute_diversity_signature(const ScheduleTree &candidate,
                                               const FuncGraphInfo &dag,
                                               const Subgraph &sg,
                                               bool is_gpu,
                                               const PrunerConfig &ptune) {
    const std::unordered_set<int> cut_sinks(sg.root_cut_func_indices.begin(),
                                            sg.root_cut_func_indices.end());
    SubgraphPlacementSummary summary;
    std::ostringstream fine;

    for (int f_idx : sg.func_indices) {
        const FuncNode *node_ptr = dag.node_at(f_idx);
        if (node_ptr == nullptr) {
            continue;
        }
        const FuncNode &node = *node_ptr;
        const FuncScheduleSpec *spec = candidate.spec_for(node);
        if (!spec) {
            continue;
        }

        const bool is_sink = node.is_structural_cut || node.is_output ||
                             cut_sinks.count(f_idx) || node.consumers.empty();

        bool func_has_self_wrap = false;
        int wrap_mem = -1;
        for (const StagingSpec &vn : spec->stagings) {
            if (vn.kind == StagingKind::WrapEdge) {
                wrap_mem = static_cast<int>(vn.memory_type);
                ++summary.num_shared_in;
                if (vn.memory_type == MemoryType::GPUSharedAsync) {
                    ++summary.num_async_in;
                }
                if (vn.stage_loads_in_registers) {
                    summary.has_reg_in = true;
                }
                if (!vn.compute_with_peer_func.empty()) {
                    summary.has_compute_with = true;
                }
            } else if (vn.kind == StagingKind::SelfWrapRoot) {
                func_has_self_wrap = true;
                summary.has_self_wrap = true;
                if (vn.memory_type == MemoryType::Tile) {
                    summary.has_matrix_tile = true;
                }
            } else if (vn.kind == StagingKind::SplitCone) {
                summary.has_split_cone = true;
            }
        }
        // Also detect upstream `SplitCone` clones targeting a consumer inside this subgraph
        // (e.g. `gPyramid0.clone_in(f4)` anchored inside `gPyramid1`).
        for (const std::string &pname : node.producers) {
            if (const FuncScheduleSpec *ps = candidate.find_func(pname)) {
                for (const StagingSpec &vn : ps->stagings) {
                    if (vn.kind == StagingKind::SplitCone &&
                        std::find(vn.consumer_funcs.begin(), vn.consumer_funcs.end(), node.name) !=
                            vn.consumer_funcs.end()) {
                        summary.has_split_cone = true;
                        break;
                    }
                }
            }
        }
        fine << static_cast<int>(spec->placement) << ':'
             << static_cast<int>(spec->memory_type) << ':'
             << (spec->fold_storage.has_value() ? 1 : 0) << ':'
             << spec->unroll_factor << ':'
             << (func_has_self_wrap ? 1 : 0) << ':'
             << wrap_mem << ';';

        summary.max_reg_unroll = (std::max)(summary.max_reg_unroll, spec->unroll_factor);
        if (!spec->compute_with_func.empty()) {
            summary.has_compute_with = true;
        }
        if (!spec->tile_extents.empty()) {
            summary.has_tensor_tile = true;
        }
        for (const auto &st : spec->stages) {
            if (st.rfactor.enabled) {
                summary.has_rfactor = true;
            }
            if (st.use_atomic) {
                summary.has_atomic = true;
            }
            if (!st.sme_streaming_var().empty()) {
                summary.has_sme_streaming = true;
            }
            for (const auto &lb : st.bindings) {
                if (lb.annotation == LoopAnnotation::GPULane) {
                    summary.has_gpu_lanes = true;
                }
            }
        }
        if (spec->memory_type == MemoryType::Tile) {
            summary.has_matrix_tile = true;
        }
        if (spec->memory_type == MemoryType::GPUShared) {
            ++summary.num_gpu_shared;
        } else if (is_gpu && spec->placement == PlacementKind::ComputeAt &&
                   spec->memory_type == MemoryType::Register) {
            ++summary.num_gpu_reg;
        }

        if (is_sink) {
            const auto [tx, ty] = infer_tile_xy(node, *spec);
            (void)tx;
            if (ty > 1) {
                summary.sink_has_2d_tile = true;
            }
            if (!spec->stages.empty()) {
                for (const SplitDirective &sp : spec->stages[0].splits) {
                    if (!sp.is_rvar && sp.inner_var == "pg_xtile") {
                        summary.sink_has_x_tile = true;
                    } else if (!sp.is_rvar && sp.outer_var == "pg_yio") {
                        summary.sink_has_phase_y = true;
                    }
                }
            }
            if (spec->unroll_factor > 1) {
                summary.sink_has_unroll = true;
            }
            if (node.root_bounds.size() >= 3 &&
                !is_channel_hoisted_outside_spatial_tile(node, *spec, node.root_bounds[2].var)) {
                summary.sink_has_inner_perm = true;
            }
            continue;
        }

        switch (spec->placement) {
        case PlacementKind::ComputeInline:
            ++summary.num_inline;
            break;
        case PlacementKind::StoreAtComputeAt:
            ++summary.num_sliding_window;
            break;
        case PlacementKind::ComputeAt: {
            const auto [tx, ty] = infer_tile_xy(node, *spec);
            (void)tx;
            if (ty > 1 || spec->memory_type == MemoryType::GPUShared) {
                ++summary.num_tile_2d;
            } else {
                ++summary.num_strip_1d;
            }
            break;
        }
        case PlacementKind::ComputeRoot: {
            const bool is_fused_tile_mma = std::any_of(
                spec->stagings.begin(), spec->stagings.end(), [](const StagingSpec &vn) {
                    return vn.kind == StagingKind::SelfWrapRoot &&
                           vn.memory_type == MemoryType::Tile &&
                           !vn.anchor_func.empty() && !vn.compute_at_var.empty();
                });
            if (is_fused_tile_mma) {
                ++summary.num_gpu_shared;
                ++summary.num_tile_2d;
            } else {
                ++summary.num_internal_root;
            }
            break;
        }
        }
    }

    std::string coarse = classify_base_coarse_archetype(summary, is_gpu, ptune);
    const bool is_all_root = (coarse == "cpu_conservative_root" || coarse == "gpu_multi_kernel");
    if (summary.has_rfactor) {
        coarse += "+rfactor";
    } else if (summary.has_atomic) {
        coarse += "+atomic";
    }
    if (!is_all_root) {
        if (summary.num_async_in > 0) {
            coarse += "+cp_async";
        } else if (summary.has_reg_in) {
            coarse += "+reg_in";
        } else if (summary.num_shared_in > 0) {
            coarse += "+sh_in";
        }
        if (summary.max_reg_unroll >= ptune.reg_unroll_archetype_large) {
            coarse += "+reg8";
        } else if (summary.max_reg_unroll >= ptune.reg_unroll_archetype_small) {
            coarse += "+reg2d";
        }
        if (summary.has_tensor_tile) {
            coarse += summary.has_gpu_lanes ? "+tensor1w" : "+tensor";
        } else if (summary.has_gpu_lanes && (!is_gpu || summary.num_internal_root == 0)) {
            coarse += "+lanes";
        }
        if (summary.has_compute_with && (!is_gpu || summary.num_internal_root > 0)) {
            coarse += "+cwith";
        }
        if (summary.sink_has_inner_perm) {
            coarse += "+perm_in";
        }
        if (!is_gpu && summary.sink_has_phase_y) {
            coarse += "+py";
        }
    }

    if (summary.has_self_wrap) {
        coarse += "+selfwrap";
    }
    if (summary.has_split_cone) {
        coarse += "+clone";
    }
    if (summary.has_matrix_tile) {
        coarse += "+mma";
    }
    if (summary.has_sme_streaming) {
        coarse += "+sme2";
    }

    fine << "|rf=" << (summary.has_rfactor ? 1 : 0)
         << "|at=" << (summary.has_atomic ? 1 : 0)
         << "|sw=" << (summary.has_self_wrap ? 1 : 0)
         << "|mma=" << (summary.has_matrix_tile ? 1 : 0)
         << "|cl=" << (summary.has_split_cone ? 1 : 0)
         << "|sme2=" << (summary.has_sme_streaming ? 1 : 0)
         << "|cw=" << (summary.has_compute_with ? 1 : 0)
         << "|2d=" << (summary.sink_has_2d_tile ? 1 : 0)
         << "|xt=" << (summary.sink_has_x_tile ? 1 : 0);

    return {coarse, fine.str()};
}

struct EvaluatedCandidate {
    ScheduleTree tree;
    uint64_t hash = 0;
    uint64_t name_free_hash = 0;
    double roofline_ns = 0.0;
    double onchip_traffic_ns = 0.0;
    int gpu_tiebreak = 0;
    DiversitySignature sig;
};

// Tie-break score (higher is better) for GPU schedules with equal Roofline bounds: prefers
// full-warp X coalescing (`tile_x >= warp`) and higher threadgroup occupancy up to
// `min(max_threads_per_threadgroup, 8 * warp)` instead of breaking ties by structural hash.
int compute_gpu_block_tiebreak_score(const ScheduleTree &candidate,
                                     const FuncGraphInfo &dag,
                                     const Subgraph *sg,
                                     const HardwareProfile &hw) {
    if (!sg || sg->func_indices.empty()) {
        return 0;
    }
    const int sink_idx = !sg->root_cut_func_indices.empty() ?
                             sg->root_cut_func_indices.back() :
                             sg->func_indices.back();
    const FuncNode *sink_node = dag.node_at(sink_idx);
    const FuncScheduleSpec *spec = sink_node ? candidate.spec_for(*sink_node) : nullptr;
    if (!spec || spec->stages.empty()) {
        return 0;
    }
    const int warp = (std::max)(1, hw.gpu.warp_or_simdgroup_width);
    const int target_threads =
        (std::min)((std::max)(warp, hw.gpu.max_threads_per_threadgroup), warp * 8);
    int bx = (std::max)(1, spec->tile_x);
    int by = (std::max)(1, spec->tile_y);
    const StageScheduleSpec &st0 = spec->stages[0];
    std::vector<std::string> thread_vars;
    for (const LoopBinding &lb : st0.bindings) {
        if (lb.annotation == LoopAnnotation::GPUThread ||
            lb.annotation == LoopAnnotation::GPULane) {
            thread_vars.push_back(lb.var);
        }
    }
    auto find_var_ext = [&](const std::string &vname) -> int {
        for (const SplitDirective &sp : st0.splits) {
            if (sp.inner_var == vname) {
                return sp.factor;
            }
        }
        // Coarsened splits bind the outer half (`txf / cx`) to `GPUThread`/`GPULane`.
        for (const SplitDirective &sp_in : st0.splits) {
            if (sp_in.outer_var == vname && sp_in.factor >= 1) {
                for (const SplitDirective &sp_out : st0.splits) {
                    if (sp_out.inner_var == sp_in.old_var && sp_out.factor >= sp_in.factor) {
                        return sp_out.factor / sp_in.factor;
                    }
                }
            }
        }
        return 0;
    };
    if (!thread_vars.empty()) {
        const int tx0 = find_var_ext(thread_vars[0]);
        if (tx0 >= 1) {
            bx = tx0;
        }
        if (thread_vars.size() >= 2) {
            int ty_prod = 1;
            for (size_t ti = 1; ti < thread_vars.size(); ++ti) {
                const int tk = find_var_ext(thread_vars[ti]);
                if (tk >= 1) {
                    ty_prod *= tk;
                }
            }
            by = (std::max)(1, ty_prod);
        } else {
            by = 1;
        }
    }
    const int threads = (std::min)(target_threads, bx * by);
    const int coalesced_bonus = (bx >= warp) ? (target_threads + 1) : 0;
    return coalesced_bonus + threads;
}

// Deduplicates input schedules by `structural_hash()`, preserving first-seen order.
std::vector<ScheduleTree> deduplicate_candidates_by_hash(std::vector<ScheduleTree> candidates) {
    std::vector<ScheduleTree> unique_inputs;
    unique_inputs.reserve(candidates.size());
    std::unordered_set<uint64_t> seen_hashes;
    for (auto &cand : candidates) {
        if (seen_hashes.insert(cand.structural_hash()).second) {
            unique_inputs.push_back(std::move(cand));
        }
    }
    return unique_inputs;
}

int64_t quantize_onchip_traffic_key(double ns) {
    if (!std::isfinite(ns) || ns <= 0.0) {
        return 0;
    }
    return std::llround(std::log1p(ns) * 1e6);
}

// Retains soft-bounded candidates (excluding `is_hard_reject` violations) plus a
// baseline schedule when strict cache bounds prune every candidate in `subgraph_id`.
std::vector<ScheduleTree> build_soft_bounded_fallback_candidates(
    std::vector<ScheduleTree> &unique_inputs,
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    int subgraph_id,
    const Target &target,
    const HardwareProfile &hw,
    const HardwareModel &hw_model,
    int k,
    uint64_t memory_limit_bytes,
    const TuningConfig &tuning) {
    aslog(1) << "ProfileGuided: strict cache bounds pruned all " << unique_inputs.size()
             << " candidates in subgraph " << subgraph_id
             << "; retaining top soft-bounded candidates + baseline.\n";

    Subgraph fallback_sg;
    const Subgraph *sg = resolve_subgraph(dag, subgraph_id, &fallback_sg);

    struct SoftFallbackEntry {
        double roofline_ns = 0.0;
        double onchip_traffic_ns = 0.0;
        uint64_t name_free_hash = 0;
        uint64_t hash = 0;
        ScheduleTree tree;
    };
    std::vector<SoftFallbackEntry> soft_pool;
    for (auto &cand : unique_inputs) {
        const PruneDecision dec = evaluate_and_prune_subgraph(
            cand, dag, trace, subgraph_id, hw_model, memory_limit_bytes, tuning);
        if (!is_hard_reject(dec.reject_kind) &&
            std::isfinite(dec.roofline_lower_bound_ns) &&
            dec.roofline_lower_bound_ns > 0.0) {
            const uint64_t h = cand.structural_hash();
            const uint64_t nfh = compute_name_free_schedule_hash(cand, dag, sg);
            soft_pool.push_back(SoftFallbackEntry{
                dec.roofline_lower_bound_ns,
                dec.onchip_traffic_ns,
                nfh,
                h,
                std::move(cand)});
        }
    }
    std::sort(soft_pool.begin(), soft_pool.end(),
              [](const SoftFallbackEntry &a, const SoftFallbackEntry &b) {
                  if (a.roofline_ns != b.roofline_ns) {
                      return a.roofline_ns < b.roofline_ns;
                  }
                  const int64_t qa = quantize_onchip_traffic_key(a.onchip_traffic_ns);
                  const int64_t qb = quantize_onchip_traffic_key(b.onchip_traffic_ns);
                  if (qa != qb) {
                      return qa < qb;
                  }
                  if (a.name_free_hash != b.name_free_hash) {
                      return a.name_free_hash < b.name_free_hash;
                  }
                  return a.hash < b.hash;
              });

    std::vector<ScheduleTree> fallback_out;
    const int keep_soft = (std::min)((std::max)(1, k - 1), static_cast<int>(soft_pool.size()));
    for (int i = 0; i < keep_soft; ++i) {
        fallback_out.push_back(std::move(soft_pool[static_cast<size_t>(i)].tree));
    }

    ScheduleTree baseline = generate_baseline_schedule(dag, target, hw, tuning);
    if (!baseline.funcs.empty()) {
        (void)evaluate_and_prune_subgraph(
            baseline, dag, trace, subgraph_id, hw_model, memory_limit_bytes, tuning);
    }
    if (!baseline.funcs.empty() || fallback_out.empty()) {
        fallback_out.push_back(std::move(baseline));
    }
    return fallback_out;
}

// Selects up to `k` indices from Roofline-sorted `feasible` across 3 passes (coarse archetype
// representatives, fine placement signatures up to `k / 2`, then pure Roofline rank), ordering
// fused archetypes ahead of multi-kernel `AllRoot` in Pass 1 so fast-compiling fused schedules
// run first under tight profiling budgets.
std::vector<size_t> select_diverse_top_k_indices(const std::vector<EvaluatedCandidate> &feasible,
                                                 int k) {
    std::vector<bool> picked(feasible.size(), false);
    std::vector<size_t> selected_indices;
    selected_indices.reserve(static_cast<size_t>(k));

    std::unordered_set<std::string> seen_coarse;
    for (size_t i = 0; i < feasible.size() && static_cast<int>(selected_indices.size()) < k; ++i) {
        if (seen_coarse.insert(feasible[i].sig.coarse_archetype).second) {
            picked[i] = true;
            selected_indices.push_back(i);
        }
    }

    const int fine_diversity_cap = (std::max)(static_cast<int>(selected_indices.size()), k / 2);
    std::unordered_set<std::string> seen_fine;
    for (size_t idx : selected_indices) {
        seen_fine.insert(feasible[idx].sig.fine_signature);
    }
    for (size_t i = 0;
         i < feasible.size() && static_cast<int>(selected_indices.size()) < fine_diversity_cap;
         ++i) {
        if (!picked[i] && seen_fine.insert(feasible[i].sig.fine_signature).second) {
            picked[i] = true;
            selected_indices.push_back(i);
        }
    }

    for (size_t i = 0; i < feasible.size() && static_cast<int>(selected_indices.size()) < k; ++i) {
        if (!picked[i]) {
            picked[i] = true;
            selected_indices.push_back(i);
        }
    }

    const size_t num_pass1 = seen_coarse.size();
    if (selected_indices.size() > num_pass1) {
        std::sort(selected_indices.begin() + static_cast<std::ptrdiff_t>(num_pass1),
                  selected_indices.end());
    }
    const double best_roofline_ns = feasible[0].roofline_ns;
    auto is_competitive_fused = [&](size_t idx) {
        const bool is_root =
            feasible[idx].sig.coarse_archetype.rfind("cpu_conservative_root", 0) == 0 ||
            feasible[idx].sig.coarse_archetype.rfind("gpu_multi_kernel", 0) == 0;
        return !is_root && feasible[idx].roofline_ns <= best_roofline_ns * 3.0;
    };
    std::stable_sort(
        selected_indices.begin(),
        selected_indices.begin() + static_cast<std::ptrdiff_t>((std::min)(num_pass1, selected_indices.size())),
        [&](size_t a, size_t b) {
            const bool a_fused = is_competitive_fused(a);
            const bool b_fused = is_competitive_fused(b);
            if (a_fused != b_fused) {
                return a_fused;
            }
            return feasible[a].roofline_ns < feasible[b].roofline_ns;
        });

    return selected_indices;
}

}  // namespace

std::vector<ScheduleTree> filter_and_rank_candidates(std::vector<ScheduleTree> candidates,
                                                     const FuncGraphInfo &dag,
                                                     const TraceReport &trace,
                                                     int subgraph_id,
                                                     const Target &target,
                                                     const HardwareProfile &hw,
                                                     int keep_top_k,
                                                     uint64_t memory_limit_bytes,
                                                     const TuningConfig &tuning,
                                                     SubgraphPruneStats *stats_out) {
    const int k = (std::max)(1, keep_top_k);
    Subgraph fallback_sg;
    const Subgraph *sg = resolve_subgraph(dag, subgraph_id, &fallback_sg);

    std::vector<ScheduleTree> unique_inputs = deduplicate_candidates_by_hash(std::move(candidates));
    if (stats_out != nullptr) {
        *stats_out = SubgraphPruneStats{};
        stats_out->unique_count = static_cast<int>(unique_inputs.size());
    }

    std::vector<EvaluatedCandidate> feasible;
    feasible.reserve(unique_inputs.size());
    std::map<uint64_t, size_t> feasible_by_hash;

    std::map<std::string, int> reject_hist;

    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    for (auto &cand : unique_inputs) {
        const PruneDecision dec = evaluate_and_prune_subgraph(
            cand, dag, trace, subgraph_id, hw_model, memory_limit_bytes, tuning);

        if (!dec.feasible) {
            const std::string tag = dec.reject_reason.substr(0, dec.reject_reason.find(':'));
            reject_hist[tag]++;
            continue;
        }

        const uint64_t post_hash = cand.structural_hash();
        const uint64_t nf_hash = compute_name_free_schedule_hash(cand, dag, sg);
        const bool is_gpu = sg ? candidate_uses_gpu(cand, *sg, dag, hw_model) : hw_model.caps.is_gpu;
        DiversitySignature sig = sg ?
                                     compute_diversity_signature(cand, dag, *sg, is_gpu, tuning.pruner) :
                                     DiversitySignature{"default", "default"};

        const int gpu_tb = is_gpu ? compute_gpu_block_tiebreak_score(cand, dag, sg, hw) : 0;
        const auto existing_it = feasible_by_hash.find(post_hash);
        if (existing_it == feasible_by_hash.end()) {
            feasible_by_hash[post_hash] = feasible.size();
            feasible.push_back(EvaluatedCandidate{
                std::move(cand),
                post_hash,
                nf_hash,
                dec.roofline_lower_bound_ns,
                dec.onchip_traffic_ns,
                gpu_tb,
                std::move(sig)});
        } else if (dec.roofline_lower_bound_ns < feasible[existing_it->second].roofline_ns) {
            feasible[existing_it->second].tree = std::move(cand);
            feasible[existing_it->second].name_free_hash = nf_hash;
            feasible[existing_it->second].roofline_ns = dec.roofline_lower_bound_ns;
            feasible[existing_it->second].onchip_traffic_ns = dec.onchip_traffic_ns;
            feasible[existing_it->second].gpu_tiebreak = gpu_tb;
            feasible[existing_it->second].sig = std::move(sig);
        }
    }

    for (const auto &[rtag, cnt] : reject_hist) {
        aslog(2) << "ProfileGuided [Phase 2]: subgraph " << subgraph_id
                 << " rejected " << cnt << " by " << rtag << "\n";
    }
    if (stats_out != nullptr) {
        stats_out->feasible_count = static_cast<int>(feasible.size());
        stats_out->reject_histogram = reject_hist;
    }

    if (feasible.empty()) {
        if (stats_out != nullptr) {
            stats_out->soft_fallback_used = true;
        }
        return build_soft_bounded_fallback_candidates(
            unique_inputs, dag, trace, subgraph_id,
            target, hw, hw_model, k, memory_limit_bytes, tuning);
    }

    std::sort(feasible.begin(), feasible.end(),
              [](const EvaluatedCandidate &a, const EvaluatedCandidate &b) {
                  if (a.roofline_ns != b.roofline_ns) {
                      return a.roofline_ns < b.roofline_ns;
                  }
                  if (a.gpu_tiebreak != b.gpu_tiebreak) {
                      return a.gpu_tiebreak > b.gpu_tiebreak;
                  }
                  const int64_t qa = quantize_onchip_traffic_key(a.onchip_traffic_ns);
                  const int64_t qb = quantize_onchip_traffic_key(b.onchip_traffic_ns);
                  if (qa != qb) {
                      return qa < qb;
                  }
                  if (a.name_free_hash != b.name_free_hash) {
                      return a.name_free_hash < b.name_free_hash;
                  }
                  return a.hash < b.hash;
              });

    if (static_cast<int>(feasible.size()) <= k) {
        std::vector<ScheduleTree> all_kept;
        all_kept.reserve(feasible.size());
        for (auto &ec : feasible) {
            if (stats_out != nullptr) {
                stats_out->selected_archetypes.push_back(ec.sig.coarse_archetype);
            }
            all_kept.push_back(std::move(ec.tree));
        }
        return all_kept;
    }

    const std::vector<size_t> selected_indices = select_diverse_top_k_indices(feasible, k);
    std::vector<ScheduleTree> result;
    result.reserve(selected_indices.size());
    for (size_t pos = 0; pos < selected_indices.size(); ++pos) {
        const size_t idx = selected_indices[pos];
        aslog(2) << "ProfileGuided [Phase 2]: subgraph " << subgraph_id << " cand #" << pos
                 << " archetype=" << feasible[idx].sig.coarse_archetype
                 << " roofline_ms=" << (feasible[idx].roofline_ns * 1e-6) << "\n";
        if (stats_out != nullptr) {
            stats_out->selected_archetypes.push_back(feasible[idx].sig.coarse_archetype);
        }
        result.push_back(std::move(feasible[idx].tree));
    }
    return result;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
