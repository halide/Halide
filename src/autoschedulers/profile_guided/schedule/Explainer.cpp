#include "schedule/Explainer.h"

#include "analysis/Dataflow.h"
#include "estimates/Estimates.h"
#include "hardware/Model.h"
#include "schedule/Directives.h"
#include "schedule/Schedule.h"
#include "schedule/Simulation.h"
#include "tactics/Tactics.h"
#include "util/Format.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Classifies a buffer's size against the CPU cache tiers in `HardwareModel::memory`.
std::string cache_fit(double bytes, const HardwareModel &hw_model) {
    const CacheHierarchy &c = hw_model.raw_profile.cache_hierarchy;
    const MemoryTierSpec *l1 = hw_model.memory.find_tier(MemoryTierId::L1D);
    const MemoryTierSpec *l2 = hw_model.memory.find_tier(MemoryTierId::L2);
    const MemoryTierSpec *llc = hw_model.memory.find_tier(MemoryTierId::SLCOrLLC);

    const double l1_cap = static_cast<double>(
        (l1 != nullptr && l1->capacity_bytes > 0) ? l1->capacity_bytes : c.l1d_bytes_per_core);
    const double l2_cap = static_cast<double>(
        (l2 != nullptr && l2->capacity_bytes > 0) ? l2->capacity_bytes : c.l2_bytes_per_core);
    const double llc_cap = static_cast<double>(
        (llc != nullptr && llc->capacity_bytes > 0) ? llc->capacity_bytes : c.slc_or_l3_bytes);

    if (bytes <= l1_cap) {
        return "fits in L1";
    }
    if (bytes <= l2_cap) {
        return "fits in L2";
    }
    const std::string llc_str = format_bytes(llc_cap);
    if (bytes <= llc_cap) {
        return "fits in the " + llc_str + " last-level cache";
    }
    return "exceeds the " + llc_str + " last-level cache, so it goes through DRAM";
}

const char *memory_phrase(MemoryType m) {
    switch (m) {
    case MemoryType::Stack:
        return "Kept on the stack, so it needs no heap allocation.";
    case MemoryType::Register:
        return "Held in registers.";
    case MemoryType::Tile:
        return "Held in hardware matrix tile registers.";
    case MemoryType::GPUShared:
        return "Kept in GPU shared memory.";
    case MemoryType::GPUSharedAsync:
        return "Kept in GPU shared memory, filled with asynchronous copies.";
    case MemoryType::LockedCache:
        return "Kept in locked cache.";
    case MemoryType::VTCM:
        return "Kept in VTCM.";
    default:
        return nullptr;
    }
}

const char *memory_name(MemoryType m) {
    switch (m) {
    case MemoryType::Stack:
        return "a stack";
    case MemoryType::Register:
        return "a register";
    case MemoryType::GPUShared:
    case MemoryType::GPUSharedAsync:
        return "a shared-memory";
    default:
        return "a local";
    }
}

std::string origin_of(const StageLoopMetadata &li, const std::string &var) {
    auto it = li.origin_dim.find(var);
    return it == li.origin_dim.end() ? var : it->second;
}

int64_t extent_of(const StageLoopMetadata &li, const std::string &var) {
    auto it = li.known_extent.find(var);
    return it == li.known_extent.end() ? 0 : it->second;
}

// Layer 1 (stage loop nest facts) + Layer 2 (stage TargetDirectives) + Layer 4 (hardware stage checks).
void describe_stage(const FuncNode &node,
                    const FuncScheduleSpec &spec,
                    size_t stage_pos,
                    bool at_root,
                    const Target &target,
                    const HardwareModel &hw_model,
                    const std::vector<std::string> &storage_args,
                    std::vector<std::string> &parts,
                    std::vector<std::string> &checks) {
    const StageScheduleSpec &st = spec.stages[stage_pos];
    const HardwareProfile &hw = hw_model.raw_profile;
    const bool is_gpu = hw_model.caps.is_gpu;
    const StageLoopMetadata li = compute_stage_loop_metadata(node, spec, stage_pos, at_root);
    const std::string prefix = st.stage_index == 0 ? "" : "Update " + std::to_string(st.stage_index) + ": ";
    std::vector<std::string> facts;

    std::set<std::string> bound_vars;
    for (const LoopBinding &b : st.bindings) {
        if (b.annotation == LoopAnnotation::Vectorize || b.annotation == LoopAnnotation::Unroll) {
            bound_vars.insert(b.var);
        }
    }
    std::vector<std::string> tile_dims;
    std::vector<std::string> tile_sizes;
    for (const SplitDirective &sp : st.splits) {
        const bool first_level = std::find(storage_args.begin(), storage_args.end(), sp.old_var) != storage_args.end();
        if (first_level && !sp.is_rvar && !bound_vars.count(sp.inner_var) && sp.factor > 1) {
            tile_dims.push_back(sp.old_var);
            tile_sizes.push_back(std::to_string(sp.factor));
        }
    }
    if (!tile_dims.empty()) {
        facts.push_back("tiled " + join_strings(tile_sizes, "x") + " over " + join_strings(tile_dims, ", "));
    }

    const int threads = (std::max)(1, hw.core_topology.effective_threads());
    int64_t tasks = 1;
    bool tasks_known = true;
    std::vector<std::string> par_dims;
    int64_t gpu_threads = 1;
    bool any_gpu_thread = false;
    for (const LoopBinding &b : st.bindings) {
        const int64_t e = extent_of(li, b.var);
        const std::string dim = origin_of(li, b.var);
        switch (b.annotation) {
        case LoopAnnotation::Parallel:
            par_dims.push_back(dim);
            tasks_known = tasks_known && e > 0;
            tasks *= (std::max<int64_t>)(1, e);
            break;
        case LoopAnnotation::Vectorize:
            if (e > 0) {
                facts.push_back(std::to_string(e) + "-wide vectors over " + dim);
            } else {
                facts.push_back("vectorized over " + dim);
            }
            break;
        case LoopAnnotation::Unroll:
            facts.push_back("unrolled " + dim + (e > 0 ? " (" + std::to_string(e) + ")" : ""));
            break;
        case LoopAnnotation::GPUBlock:
            par_dims.push_back(dim);
            break;
        case LoopAnnotation::GPUThread:
        case LoopAnnotation::GPULane:
            any_gpu_thread = true;
            gpu_threads *= (std::max<int64_t>)(1, e);
            break;
        default:
            break;
        }
    }

    const DirectiveExplainContext dir_ctx{node, spec, target, hw_model, storage_args};
    TargetDirectiveRegistry::instance().explain_stage_directives(st, dir_ctx, facts);

    if (is_gpu && any_gpu_thread) {
        facts.push_back("GPU blocks of " + std::to_string(gpu_threads) + " threads");
    } else if (!par_dims.empty()) {
        if (at_root && st.stage_index == 0 && tasks_known) {
            facts.push_back(std::to_string(tasks) + " parallel tasks over " + join_strings(par_dims, ", ") +
                            " (~" + format_ratio(static_cast<double>(tasks) / threads) + " per hardware thread)");
        } else {
            facts.push_back("parallel over " + join_strings(par_dims, ", "));
        }
    }
    if (!facts.empty()) {
        std::string s = prefix + join_strings(facts, "; ") + ".";
        s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
        parts.push_back(s);
    }
    if (st.rfactor.enabled) {
        parts.push_back(prefix + "The reduction over " + st.rfactor.rvar_name + " is split into " +
                        std::to_string(st.rfactor.factor) +
                        " independent partial results (rfactor) that run in parallel and are then combined.");
    }
    if (st.use_atomic) {
        parts.push_back(prefix + "Updates use atomic operations so they can run in parallel.");
    }
    for (const PrefetchSpec &pf : st.prefetches) {
        parts.push_back(prefix + "Prefetches " + pf.target_func + " " + std::to_string(pf.offset) +
                        " iteration(s) ahead.");
    }

    diagnose_stage_hardware_checks(node, spec, stage_pos, at_root, hw_model, checks);
}

// Layer 3: Explains surviving tactic provenance (with empirical timings when measured), any
// accepted `DecisionLog::rewrites` not already represented, or falls back to post-hoc
// `ScheduleTactic::explain_applied` for schedules without attached provenance.
void append_tactic_explanations(const ExplainContext &ectx,
                                int func_idx,
                                const FuncScheduleSpec &spec,
                                std::vector<std::string> &parts) {
    std::set<std::string> explained_tactics;
    for (const TacticAttribution &attr : spec.tactic_attributions) {
        if (attr.tactic_name.empty()) {
            continue;
        }
        std::string s = "Tactic " + attr.tactic_name;
        if (!attr.rationale.empty()) {
            s += ": " + attr.rationale;
        }
        if (attr.measured_before_ms > 0.0 && attr.measured_after_ms > 0.0) {
            s += " (measured " + format_ms_value(attr.measured_before_ms) + " -> " +
                 format_ms_value(attr.measured_after_ms);
            if (attr.measured_before_ms > attr.measured_after_ms) {
                s += ", " + format_ratio(attr.measured_before_ms / attr.measured_after_ms) + "x faster";
            }
            s += ")";
        }
        s += ".";
        parts.push_back(std::move(s));
        explained_tactics.insert(attr.tactic_name);
    }

    if (ectx.log != nullptr) {
        for (const RewriteProposalEntry &rw : ectx.log->rewrites) {
            if (!rw.accepted || explained_tactics.count(rw.operator_name) > 0) {
                continue;
            }
            const bool hits_func = std::find(rw.target_funcs.begin(), rw.target_funcs.end(),
                                             spec.func_name) != rw.target_funcs.end();
            if (!hits_func) {
                continue;
            }
            std::string s = "Tactic " + rw.operator_name + " accepted during search";
            if (rw.measured_ms > 0.0) {
                s += " (measured " + format_ms_value(rw.measured_ms) + ")";
            }
            s += ".";
            parts.push_back(std::move(s));
            explained_tactics.insert(rw.operator_name);
        }
    }

    if (spec.tactic_attributions.empty()) {
        for (const TacticDef *tactic : TacticRegistry::default_registry().tactics()) {
            if (tactic->explain_applied == nullptr) {
                continue;
            }
            std::string note = tactic->explain_applied(ectx, func_idx);
            if (!note.empty()) {
                parts.push_back(std::move(note));
            }
        }
    }
}

std::string explain_func(const ExplainContext &ectx,
                         int func_idx,
                         const FuncNode &node,
                         const FuncScheduleSpec &spec) {
    std::vector<std::string> parts;
    std::vector<std::string> checks;
    const Target &target = ectx.target;
    const HardwareModel &hw_model = ectx.hw_model;
    const bool gpu = hw_model.caps.is_gpu;
    const Type t = node.output_types.empty() ? Float(32) : node.output_types[0];
    const bool at_root = node.is_output || spec.placement == PlacementKind::ComputeRoot;

    std::vector<int64_t> required;
    std::vector<std::string> shape;
    for (const DimBound &db : node.root_bounds) {
        required.push_back(db.extent_est);
        shape.push_back(std::to_string(db.extent_est));
    }
    const std::vector<std::string> storage_args = get_pure_storage_args(node);
    double buffer_bytes = static_cast<double>(node.bytes_per_point);
    for (int64_t e : round_up_computed_extents(spec, storage_args, required)) {
        buffer_bytes *= static_cast<double>(e);
    }

    // Layer 1: Placement & memory hierarchy residency facts.
    if (node.is_output) {
        parts.push_back("Pipeline output (" + join_strings(shape, "x") + " " + format_type_name(t) + ", " +
                        format_bytes(buffer_bytes) + ").");
    } else {
        switch (spec.placement) {
        case PlacementKind::ComputeInline:
            if (node.prefer_inline) {
                parts.push_back("Inlined into " + format_names_list(node.consumers) +
                                ": recomputing it where it is used (~" + format_ms(node.recompute_ns) +
                                ") is cheaper than storing it at root (" +
                                format_bytes(static_cast<double>(node.estimated_root_bytes)) + ", ~" +
                                format_ms(node.materialize_ns) + " to compute, allocate, and move through memory).");
            } else {
                parts.push_back("Inlined into " + format_names_list(node.consumers) +
                                ": recomputed where it is used, with no buffer.");
            }
            break;
        case PlacementKind::ComputeRoot: {
            std::string s = "At root: " + join_strings(shape, "x") + " " + format_type_name(t) + " (" +
                            format_bytes(buffer_bytes) + ", " +
                            (gpu ? std::string("in GPU memory") : cache_fit(buffer_bytes, hw_model)) + ")";
            if (node.consumers.size() > 1) {
                s += ", computed once and shared by its " + std::to_string(node.consumers.size()) +
                     " consumers (" + format_names_list(node.consumers) + ")";
            }
            parts.push_back(s + ".");
            break;
        }
        case PlacementKind::ComputeAt: {
            std::string s = "Computed per " + spec.compute_at_func + "." + spec.compute_at_var +
                            " iteration, right before use, so it never needs a full-size buffer";
            if (spec.est_l1_bytes > 0) {
                s += " (~" + format_bytes(static_cast<double>(spec.est_l1_bytes)) + " each, " +
                     cache_fit(static_cast<double>(spec.est_l1_bytes), hw_model) + ")";
            }
            parts.push_back(s + ".");
            break;
        }
        case PlacementKind::StoreAtComputeAt: {
            const std::string store_f = spec.store_at_func.empty() ? spec.compute_at_func : spec.store_at_func;
            std::string s = "Sliding window: stored per " + store_f + "." + spec.store_at_var + ", computed per " +
                            spec.compute_at_func + "." + spec.compute_at_var +
                            "; values from the previous iteration are reused, not recomputed";
            if (spec.fold_storage.has_value()) {
                s += " (rolling buffer of " + std::to_string(spec.fold_storage->factor) + " along " +
                     spec.fold_storage->dim_var + ")";
            }
            parts.push_back(s + ".");
            break;
        }
        }
    }

    // Storage directives are described only when `ScheduleTree::apply_to_pipeline` applies them:
    // dims must exist, and outputs keep their memory type and alignment.
    auto has_storage_dim = [&](const std::string &v) {
        return std::any_of(storage_args.begin(), storage_args.end(),
                           [&](const std::string &a) { return dim_name_matches(a, v); });
    };
    if (!node.is_output) {
        const MemoryType mem = TargetDirectiveRegistry::instance().effective_memory_type(spec);
        if (const char *m = memory_phrase(mem)) {
            parts.emplace_back(m);
        }
    }
    std::vector<std::string> storage_order;
    for (const std::string &v : spec.storage_order) {
        if (!v.empty() && has_storage_dim(v) &&
            std::find(storage_order.begin(), storage_order.end(), v) == storage_order.end()) {
            storage_order.push_back(v);
        }
    }
    if (spec.storage_order.size() >= 2 && storage_order.size() >= 2) {
        parts.push_back("Storage order (" + join_strings(storage_order, ", ") + "), innermost first.");
    }
    if (!node.is_output && spec.align_modulus > 1 && !spec.align_dim_var.empty() &&
        has_storage_dim(spec.align_dim_var)) {
        parts.push_back("Storage along " + spec.align_dim_var + " padded to a multiple of " +
                        std::to_string(spec.align_modulus) + ".");
    }

    if (spec.placement != PlacementKind::ComputeInline || node.is_output) {
        for (size_t sp_i = 0; sp_i < spec.stages.size(); ++sp_i) {
            describe_stage(node, spec, sp_i, at_root, target, hw_model, storage_args, parts, checks);
        }
    }

    for (const StagingSpec &vn : spec.stagings) {
        const std::string where = vn.effective_anchor_func() + "." + vn.compute_at_var;
        switch (vn.kind) {
        case StagingKind::WrapEdge:
            parts.push_back(std::string("A copy in ") + memory_name(vn.memory_type) + " buffer at " + where +
                            " (.in()) lets " +
                            (gpu ? "the threads of a block share loads" : "repeated reads hit a small local buffer") +
                            (vn.stage_loads_in_registers || !vn.nested_stagings.empty() ?
                                 ", and a second copy keeps each thread's values in registers" :
                                 "") +
                            ".");
            break;
        case StagingKind::SelfWrapRoot:
            parts.push_back("Computed at root through a wrapper (.in()) so it can be produced inside the wrapper's tiles.");
            break;
        case StagingKind::SplitCone:
            parts.push_back("A separate clone for " + format_names_list(vn.consumer_funcs) +
                            " (clone_in) is computed at " + where + ", so that consumer gets its own placement.");
            break;
        case StagingKind::FactorReduction:
            break;
        }
    }

    if (!spec.compute_with_func.empty()) {
        parts.push_back("Shares a loop with " + spec.compute_with_func + " at " + spec.compute_with_var +
                        " (compute_with), so both are produced in one pass.");
    }
    if (spec.async_producer) {
        parts.push_back("Runs asynchronously, overlapping with its consumer.");
    }
    if (!spec.stage_specializations.empty()) {
        parts.push_back("Has a fast path specialized for the expected runtime sizes, with a general fallback.");
    }
    if (spec.never_partition_all) {
        parts.push_back("No separate boundary-case loops are generated.");
    }

    // Layer 2: Func-level target directives via `TargetDirectiveRegistry`.
    const DirectiveExplainContext dir_ctx{node, spec, target, hw_model, storage_args};
    TargetDirectiveRegistry::instance().explain_func_directives(dir_ctx, parts);

    // Layer 3: Tactic provenance, empirical search timings, and post-hoc tactic recognition.
    append_tactic_explanations(ectx, func_idx, spec, parts);

    if (ectx.log != nullptr) {
        for (const BottleneckFuncEntry &b : ectx.log->bottlenecks) {
            if (b.func_name == node.name && b.share_pct >= 1.0) {
                parts.push_back("Measured: " + format_ratio(b.share_pct) + "% of profiled runtime.");
                break;
            }
        }
    }

    // Layer 4: Counterfactual checks from all registered tactics and DecisionCursor skips (deduplicated).
    std::set<std::string> seen_checks(checks.begin(), checks.end());
    for (const TacticDef *tactic : TacticRegistry::default_registry().tactics()) {
        if (tactic->diagnose_missed == nullptr) {
            continue;
        }
        std::string note = tactic->diagnose_missed(ectx, func_idx);
        if (!note.empty() && seen_checks.insert(note).second) {
            checks.push_back(std::move(note));
        }
    }
    if (ectx.log != nullptr) {
        for (const MissedTacticEntry &mt : ectx.log->missed_tactics) {
            if (mt.func_idx == func_idx && !mt.reason.empty() &&
                seen_checks.insert(mt.reason).second) {
                checks.push_back(mt.reason);
            }
        }
    }
    for (const std::string &c : checks) {
        parts.push_back("Check: " + c);
    }
    return join_strings(parts, " ");
}

}  // namespace

void explain_schedule(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      const Target &target,
                      const HardwareProfile &hw,
                      const DecisionLog *log,
                      const TuningConfig &tuning) {
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    const ExplainContext ectx{dag, tree, target, hw_model, tuning, log};
    for (size_t i = 0; i < tree.funcs.size(); ++i) {
        FuncScheduleSpec &spec = tree.funcs[i];
        const FuncNode *node = dag.find_node(spec.func_name);
        if (node == nullptr || node->is_extern || node->stages.empty() ||
            (node->is_wrapper && node->producers.empty() && spec.stagings.empty())) {
            spec.reason.clear();
            continue;
        }
        spec.reason = explain_func(ectx, node->topo_index, *node, spec);
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
