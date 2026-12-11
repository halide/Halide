#include "schedule/Explainer.h"

#include "analysis/Dataflow.h"
#include "hardware/Model.h"
#include "schedule/Schedule.h"
#include "schedule/State.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <sstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

std::string format_bytes(double bytes) {
    char buf[32];
    if (bytes < 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.0f B", bytes);
    } else if (bytes < 1024.0 * 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", bytes / 1024.0);
    } else if (bytes < 1024.0 * 1024.0 * 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", bytes / (1024.0 * 1024.0));
    } else {
        std::snprintf(buf, sizeof(buf), "%.1f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    }
    return buf;
}

std::string format_ratio(double r) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), r < 10.0 ? "%.1f" : "%.0f", r);
    return buf;
}

std::string format_ms(double ns) {
    char buf[32];
    const double ms = ns * 1e-6;
    std::snprintf(buf, sizeof(buf), ms < 0.1 ? "%.3f ms" : (ms < 10.0 ? "%.1f ms" : "%.0f ms"), ms);
    return buf;
}

std::string type_name(const Type &t) {
    std::string base = t.is_float() ? "float" : (t.is_uint() ? "uint" : (t.is_bool() ? "bool" : "int"));
    return t.is_bool() ? base : base + std::to_string(t.bits());
}

std::string join(const std::vector<std::string> &items, const std::string &sep) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        out += (i ? sep : "") + items[i];
    }
    return out;
}

std::string names_list(const std::vector<std::string> &names, size_t max_names = 3) {
    std::vector<std::string> shown(names.begin(), names.begin() + (std::min)(names.size(), max_names));
    std::string out = join(shown, ", ");
    if (names.size() > max_names) {
        out += " and " + std::to_string(names.size() - max_names) + " more";
    }
    return out;
}

std::string cache_fit(double bytes, const HardwareProfile &hw) {
    const CacheHierarchy &c = hw.cache_hierarchy;
    if (bytes <= static_cast<double>(c.l1d_bytes_per_core)) {
        return "fits in L1";
    }
    if (bytes <= static_cast<double>(c.l2_bytes_per_core)) {
        return "fits in L2";
    }
    const std::string llc = format_bytes(static_cast<double>(c.slc_or_l3_bytes));
    if (bytes <= static_cast<double>(c.slc_or_l3_bytes)) {
        return "fits in the " + llc + " last-level cache";
    }
    return "exceeds the " + llc + " last-level cache, so it goes through DRAM";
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

void describe_stage(const FuncNode &node,
                    const FuncScheduleSpec &spec,
                    size_t stage_pos,
                    bool at_root,
                    const HardwareModel &hw_model,
                    std::vector<std::string> &parts,
                    std::vector<std::string> &checks) {
    const StageScheduleSpec &st = spec.stages[stage_pos];
    const HardwareProfile &hw = hw_model.raw_profile;
    const bool is_gpu = hw_model.caps.is_gpu;
    const std::vector<std::string> args = get_pure_storage_args(node);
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
        const bool first_level = std::find(args.begin(), args.end(), sp.old_var) != args.end();
        if (first_level && !sp.is_rvar && !bound_vars.count(sp.inner_var) && sp.factor > 1) {
            tile_dims.push_back(sp.old_var);
            tile_sizes.push_back(std::to_string(sp.factor));
        }
    }
    if (!tile_dims.empty()) {
        facts.push_back("tiled " + join(tile_sizes, "x") + " over " + join(tile_dims, ", "));
    }

    const Type t = node.output_types.empty() ? Float(32) : node.output_types[0];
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
        case LoopAnnotation::Vectorize: {
            const int natural = is_gpu ? 1 : (std::max)(1, hw.simd.natural_lanes(t));
            if (e > 0) {
                facts.push_back(std::to_string(e) + "-wide vectors over " + dim);
                if (!is_gpu && e < natural) {
                    checks.push_back("vectors over " + dim + " are " + std::to_string(e) +
                                     " lanes, narrower than the native " + std::to_string(natural) +
                                     " for " + type_name(t) + ".");
                }
            } else {
                facts.push_back("vectorized over " + dim);
            }
            break;
        }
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
    std::string eff_sme_var = st.sme_streaming_var;
    int sme_bits = 0;
    if (const ComputeUnitSpec *sme_unit = hw_model.caps.find_unit("arm_sme2_streaming")) {
        sme_bits = sme_unit->vector_bits;
    }
    for (const TargetDirective &td : st.target_directives) {
        if (td.kind == TargetDirectiveKind::SMEStreaming && !td.var_name.empty()) {
            if (eff_sme_var.empty()) {
                eff_sme_var = td.var_name;
            }
            if (sme_bits <= 0 && td.int_value > 0) {
                sme_bits = td.int_value;
            }
            break;
        }
    }
    if (!eff_sme_var.empty() && !is_gpu && sme_bits > 0) {
        facts.push_back("SME2 streaming (" + std::to_string(sme_bits) +
                        "-bit) on " + eff_sme_var);
    }
    if (is_gpu && any_gpu_thread) {
        facts.push_back("GPU blocks of " + std::to_string(gpu_threads) + " threads");
        const int warp = (std::max)(1, hw_model.caps.warp_width);
        if (gpu_threads < warp) {
            checks.push_back("blocks have " + std::to_string(gpu_threads) +
                             " threads, fewer than one " + std::to_string(warp) + "-thread warp.");
        } else if (gpu_threads % warp != 0) {
            checks.push_back(std::to_string(gpu_threads) + " threads per block is not a multiple of the " +
                             std::to_string(warp) + "-thread warp.");
        }
    } else if (!par_dims.empty()) {
        if (at_root && st.stage_index == 0 && tasks_known) {
            facts.push_back(std::to_string(tasks) + " parallel tasks over " + join(par_dims, ", ") + " (~" +
                            format_ratio(static_cast<double>(tasks) / threads) + " per hardware thread)");
            if (tasks < threads) {
                checks.push_back("only " + std::to_string(tasks) + " parallel tasks for " +
                                 std::to_string(threads) + " hardware threads, so some cores sit idle.");
            }
        } else {
            facts.push_back("parallel over " + join(par_dims, ", "));
        }
    }
    if (!facts.empty()) {
        std::string s = prefix + join(facts, "; ") + ".";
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
}

// Flags a root buffer that a consumer reads through a data-dependent index while needing only a
// few of its values per point: computing those values at each consumer point would do less work
// than computing the whole buffer. Looks through inlined pointwise consumers (`l(x, y, k) =
// g(x, y, k) - ...` inlined into a gather of `l`), since that is where the gather happens.
void check_sparse_gathers(const FuncNode &node,
                          const FuncGraphInfo &dag,
                          const ScheduleTree &tree,
                          double buffer_bytes,
                          std::vector<std::string> &checks) {
    const double producer_points = static_cast<double>((std::max<int64_t>)(1, node.estimated_root_points));
    std::set<std::string> visited;
    std::vector<std::string> frontier{node.name};
    while (!frontier.empty()) {
        const std::string via = frontier.back();
        frontier.pop_back();
        const FuncNode *via_node = dag.find_node(via);
        if (via_node == nullptr || !visited.insert(via).second) {
            continue;
        }
        for (const std::string &cname : via_node->consumers) {
            const FuncNode *consumer = dag.find_node(cname);
            if (consumer == nullptr) {
                continue;
            }
            for (const EdgeFootprint &e : consumer->incoming_edges) {
                if (e.producer_name != via) {
                    continue;
                }
                double per_point = 1.0;
                std::vector<std::string> dims;
                for (size_t d = 0; d < e.data_dependent_dims.size() && d < via_node->root_bounds.size(); ++d) {
                    if (e.data_dependent_dims[d]) {
                        const int k = (std::max)(1, e.distinct_index_exprs_per_dim[d]);
                        per_point *= k;
                        dims.push_back(std::to_string(k) + " of " +
                                       std::to_string(via_node->root_bounds[d].extent_est) + " along " +
                                       via_node->root_bounds[d].var);
                    }
                }
                if (!dims.empty()) {
                    const double recomputed =
                        static_cast<double>((std::max<int64_t>)(1, consumer->estimated_root_points)) * per_point;
                    const double ratio = producer_points / recomputed;
                    if (ratio >= 2.0) {
                        std::string s = cname + " reads " +
                                        (via == node.name ? "this " + format_bytes(buffer_bytes) + " buffer" :
                                                            "it (via inlined " + via + ")") +
                                        " with a data-dependent index, needing " + join(dims, ", ") +
                                        " per point; computing ";
                        s += node.consumers.size() > 1 ? "a copy inside " + cname + " (clone_in)" :
                                                         "it inside " + cname;
                        checks.push_back(s + " would evaluate about " + format_ratio(ratio) + "x fewer points.");
                        return;
                    }
                    continue;
                }
                const FuncScheduleSpec *cspec = tree.find_func(cname);
                const bool inlined = cspec != nullptr && cspec->placement == PlacementKind::ComputeInline &&
                                     !consumer->is_output;
                if (inlined && e.is_pointwise && !e.is_upsample && !e.is_downsample) {
                    frontier.push_back(cname);
                }
            }
        }
    }
}

std::string explain_func(const FuncNode &node,
                         const FuncScheduleSpec &spec,
                         const ScheduleTree &tree,
                         const FuncGraphInfo &dag,
                         const Target &target,
                         const HardwareModel &hw_model,
                         const DecisionLog *log) {
    std::vector<std::string> parts;
    std::vector<std::string> checks;
    const HardwareProfile &hw = hw_model.raw_profile;
    const bool gpu = hw_model.caps.is_gpu;
    const Type t = node.output_types.empty() ? Float(32) : node.output_types[0];
    const bool at_root = node.is_output || spec.placement == PlacementKind::ComputeRoot;

    std::vector<int64_t> required;
    std::vector<std::string> shape;
    for (const DimBound &db : node.root_bounds) {
        required.push_back(db.extent_est);
        shape.push_back(std::to_string(db.extent_est));
    }
    double buffer_bytes = static_cast<double>(node.bytes_per_point);
    for (int64_t e : round_up_computed_extents(spec, get_pure_storage_args(node), required)) {
        buffer_bytes *= static_cast<double>(e);
    }

    if (node.is_output) {
        parts.push_back("Pipeline output (" + join(shape, "x") + " " + type_name(t) + ", " +
                        format_bytes(buffer_bytes) + ").");
    } else {
        switch (spec.placement) {
        case PlacementKind::ComputeInline:
            if (node.prefer_inline) {
                parts.push_back("Inlined into " + names_list(node.consumers) + ": recomputing it where it is used (~" +
                                format_ms(node.recompute_ns) + ") is cheaper than storing it at root (" +
                                format_bytes(static_cast<double>(node.estimated_root_bytes)) + ", ~" +
                                format_ms(node.materialize_ns) + " to compute, allocate, and move through memory).");
            } else {
                parts.push_back("Inlined into " + names_list(node.consumers) +
                                ": recomputed where it is used, with no buffer.");
            }
            break;
        case PlacementKind::ComputeRoot: {
            std::string s = "At root: " + join(shape, "x") + " " + type_name(t) + " (" + format_bytes(buffer_bytes) +
                            ", " + (gpu ? std::string("in GPU memory") : cache_fit(buffer_bytes, hw)) + ")";
            if (node.consumers.size() > 1) {
                s += ", computed once and shared by its " + std::to_string(node.consumers.size()) + " consumers (" +
                     names_list(node.consumers) + ")";
            }
            parts.push_back(s + ".");
            check_sparse_gathers(node, dag, tree, buffer_bytes, checks);
            if (checks.empty() && !gpu && node.consumers.size() == 1 && node.stages.size() == 1 &&
                buffer_bytes > static_cast<double>(hw.cache_hierarchy.slc_or_l3_bytes)) {
                checks.push_back("single-consumer intermediate larger than the last-level cache; fusing it into " +
                                 node.consumers[0] + " would avoid the DRAM round trip.");
            }
            break;
        }
        case PlacementKind::ComputeAt: {
            std::string s = "Computed per " + spec.compute_at_func + "." + spec.compute_at_var +
                            " iteration, right before use, so it never needs a full-size buffer";
            if (spec.est_l1_bytes > 0) {
                s += " (~" + format_bytes(static_cast<double>(spec.est_l1_bytes)) + " each, " +
                     cache_fit(static_cast<double>(spec.est_l1_bytes), hw) + ")";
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
    const std::vector<std::string> storage_args = get_pure_storage_args(node);
    auto has_storage_dim = [&](const std::string &v) {
        return std::any_of(storage_args.begin(), storage_args.end(),
                           [&](const std::string &a) { return dim_name_matches(a, v); });
    };
    if (!node.is_output) {
        MemoryType mem = spec.memory_type;
        for (const TargetDirective &td : spec.target_directives) {
            if (mem == MemoryType::Auto && td.kind == TargetDirectiveKind::StoreInTile) {
                mem = MemoryType::Tile;
            }
        }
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
        parts.push_back("Storage order (" + join(storage_order, ", ") + "), innermost first.");
    }
    if (!node.is_output && spec.align_modulus > 1 && !spec.align_dim_var.empty() &&
        has_storage_dim(spec.align_dim_var)) {
        parts.push_back("Storage along " + spec.align_dim_var + " padded to a multiple of " +
                        std::to_string(spec.align_modulus) + ".");
    }

    if (spec.placement != PlacementKind::ComputeInline || node.is_output) {
        for (size_t sp_i = 0; sp_i < spec.stages.size(); ++sp_i) {
            describe_stage(node, spec, sp_i, at_root, hw_model, parts, checks);
        }
    }

    for (const StagingSpec &vn : spec.stagings) {
        const std::string where = vn.effective_anchor_func() + "." + vn.compute_at_var;
        switch (vn.kind) {
        case StagingKind::WrapEdge:
            parts.push_back(std::string("A copy in ") + memory_name(vn.memory_type) + " buffer at " + where +
                            " (.in()) lets " + (gpu ? "the threads of a block share loads" : "repeated reads hit a small local buffer") +
                            (vn.stage_loads_in_registers ? ", and a second copy keeps each thread's values in registers" : "") +
                            ".");
            break;
        case StagingKind::SelfWrapRoot:
            parts.push_back("Computed at root through a wrapper (.in()) so it can be produced inside the wrapper's tiles.");
            break;
        case StagingKind::SplitCone:
            parts.push_back("A separate clone for " + names_list(vn.consumer_funcs) + " (clone_in) is computed at " +
                            where + ", so that consumer gets its own placement.");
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
    if (!spec.specializations.empty() || !spec.param_guards.empty()) {
        parts.push_back("Has a fast path specialized for the expected runtime sizes, with a general fallback.");
    }
    if (spec.never_partition_all) {
        parts.push_back("No separate boundary-case loops are generated.");
    }
    int eff_max_regs = spec.gpu_max_registers;
    for (const TargetDirective &td : spec.target_directives) {
        if (td.kind == TargetDirectiveKind::CUDAMaxRegisters && td.int_value > 0) {
            eff_max_regs = td.int_value;
        } else if (td.kind == TargetDirectiveKind::VNNISplitStorage && td.int_value >= 2 &&
                   !td.var_name.empty() && !node.is_output && storage_args.size() >= 2 &&
                   has_storage_dim(td.var_name)) {
            parts.push_back("Storage along " + td.var_name + " packed into " +
                            std::to_string(td.int_value) + "-element VNNI/AMX blocks.");
        }
    }
    if (eff_max_regs > 0 && target.has_feature(Target::CUDA)) {
        parts.push_back("Capped at " + std::to_string(eff_max_regs) +
                        " registers per thread to fit more threads on each SM.");
    }

    if (log != nullptr) {
        for (const BottleneckFuncEntry &b : log->bottlenecks) {
            if (b.func_name == node.name && b.share_pct >= 1.0) {
                parts.push_back("Measured: " + format_ratio(b.share_pct) + "% of profiled runtime.");
                break;
            }
        }
    }
    for (const std::string &c : checks) {
        parts.push_back("Check: " + c);
    }
    return join(parts, " ");
}

}  // namespace

void explain_schedule(ScheduleTree &tree,
                      const FuncGraphInfo &dag,
                      const Target &target,
                      const HardwareProfile &hw,
                      const DecisionLog *log,
                      const TuningConfig &tuning) {
    const HardwareModel hw_model = HardwareModel::from_profile(target, hw, tuning);
    for (FuncScheduleSpec &spec : tree.funcs) {
        const FuncNode *node = dag.find_node(spec.func_name);
        if (node == nullptr || node->is_extern || node->stages.empty() ||
            (node->is_wrapper && node->producers.empty() && spec.stagings.empty())) {
            spec.reason.clear();
            continue;
        }
        spec.reason = explain_func(*node, spec, tree, dag, target, hw_model, log);
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
