#include "search/FusionGroups.h"

#include "analysis/Dataflow.h"
#include "hardware/Calibration.h"
#include "hardware/Model.h"
#include "runner/Dispatch.h"
#include "schedule/RealizationTree.h"
#include "util/FnvHash.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

std::vector<int> group_sinks(const FuncGraphInfo &dag, const ScheduleTree &tree) {
    std::vector<FuncId> sinks = resolve_canonical_group_sinks(dag, tree);
    if constexpr (std::is_same_v<FuncId, int>) {
        return sinks;
    } else {
        return std::vector<int>(sinks.begin(), sinks.end());
    }
}

std::vector<Subgraph> partition_into_groups(const FuncGraphInfo &dag, const ScheduleTree &tree) {
    const std::vector<FuncId> sink = resolve_canonical_group_sinks(dag, tree);
    const size_t n = dag.nodes.size();
    std::vector<Subgraph> groups;
    for (FuncId s = 0; static_cast<size_t>(s) < n; ++s) {
        if (sink[static_cast<size_t>(s)] != s) {
            continue;
        }
        Subgraph g;
        g.id = static_cast<int>(groups.size());
        g.root_cut_func_indices.push_back(s);
        FuncBitSet funcs(n);
        FuncBitSet externals(n);
        detail::SmallFuncIdStack stack;
        for (FuncId i = 0; static_cast<size_t>(i) < n; ++i) {
            if (sink[static_cast<size_t>(i)] == s) {
                funcs.set(i);
                stack.push_back(i);
            }
        }
        while (!stack.empty()) {
            const FuncId i = stack.pop_back();
            detail::for_each_direct_producer_id(
                dag, dag.nodes[static_cast<size_t>(i)], [&](FuncId pi) {
                    const FuncId psink = sink[static_cast<size_t>(pi)];
                    if (psink == s) {
                        return;
                    }
                    if (psink == kInlinedGroupSink) {
                        if (!funcs.test(pi)) {
                            funcs.set(pi);
                            stack.push_back(pi);
                        }
                    } else if (psink >= 0) {
                        externals.set(psink);
                    }
                });
        }
        funcs.for_each([&](FuncId id) { g.func_indices.push_back(id); });
        externals.for_each([&](FuncId id) { g.external_producer_indices.push_back(id); });
        groups.push_back(std::move(g));
    }
    return groups;
}

int64_t intermediate_sink_bytes(const FuncGraphInfo &dag, const ScheduleTree &tree, int sink_index) {
    const FuncNode &sink = dag.nodes[sink_index];
    const FuncScheduleSpec *spec = tree.spec_for(sink);
    if (sink.is_output || spec == nullptr) {
        return 0;
    }
    std::vector<int64_t> required;
    for (const DimBound &db : sink.root_bounds) {
        required.push_back(db.extent_est);
    }
    int64_t bytes = sink.bytes_per_point;
    for (int64_t e : round_up_computed_extents(*spec, get_pure_storage_args(sink), required)) {
        bytes *= e;
    }
    return bytes;
}

bool measure_group_profile_metrics(const Pipeline &pipeline,
                                   const FuncGraphInfo &dag,
                                   const ScheduleTree &tree,
                                   const Target &target,
                                   const HardwareProfile &hw,
                                   const Options &options,
                                   BudgetTimer &timer,
                                   double reserve_sec,
                                   int &total_evals,
                                   std::map<std::string, FuncProfileMetrics> &out_metrics,
                                   DecisionLog *dlog) {
    const std::vector<Subgraph> groups = partition_into_groups(dag, tree);
    if (groups.size() < 2 || timer.expired(reserve_sec + 0.6)) {
        return false;
    }

    FuncGraphInfo gdag = dag;
    gdag.subgraphs = groups;
    Options fast_opts = options;
    fast_opts.tuning.search.timing_min_sec =
        (std::min)(0.025, options.tuning.search.timing_min_sec);
    fast_opts.tuning.search.gpu_timing_min_sec =
        (std::min)(0.06, options.tuning.search.gpu_timing_min_sec);

    const double alloc_ns_per_b =
        hw.memory_system.alloc_ns_per_byte > 0.0 ?
            hw.memory_system.alloc_ns_per_byte :
            intermediate_alloc_ns_per_byte(target);
    const HardwareCapabilities target_caps = HardwareCapabilities::from_target(target);
    const double launch_ns =
        target_caps.is_gpu ?
            (hw.memory_system.gpu_launch_ns > 0.0 ?
                 hw.memory_system.gpu_launch_ns :
                 gpu_kernel_launch_ns(target)) :
            0.0;

    std::map<std::string, FuncProfileMetrics> measured;
    double total_measured_ns = 0.0;
    for (size_t gi = 0; gi < groups.size(); ++gi) {
        if (timer.expired(reserve_sec + 0.25)) {
            break;
        }
        if (!can_isolate_subgraph(pipeline, gdag, tree, static_cast<int>(gi),
                                  target, hw, fast_opts.tuning)) {
            continue;
        }
        const double grp_timeout =
            (std::min)(4.0, (std::max)(0.8, timer.remaining_sec() - reserve_sec));
        const CandidateRunResult r = evaluate_candidate(
            pipeline, tree, gdag, target, hw, fast_opts,
            /*collect_profile_counters=*/false, grp_timeout, static_cast<int>(gi));
        ++total_evals;
        if (!r.succeeded || r.wall_time_ns <= 0.0 || !std::isfinite(r.wall_time_ns)) {
            continue;
        }

        const Subgraph &g = groups[gi];
        int64_t sink_bytes = 0;
        int sink_idx = g.root_cut_func_indices.empty() ? -1 : g.root_cut_func_indices.front();
        for (int s : g.root_cut_func_indices) {
            sink_bytes += intermediate_sink_bytes(dag, tree, s);
        }
        const double overhead_ns =
            alloc_ns_per_b * static_cast<double>(sink_bytes) +
            (sink_bytes > 0 ? launch_ns : 0.0);

        double work_sum = 0.0;
        std::vector<std::pair<int, double>> active_members;
        for (int f_idx : g.func_indices) {
            const FuncNode *fnode = dag.node_at(f_idx);
            if (fnode == nullptr) {
                continue;
            }
            const FuncScheduleSpec *fs = tree.spec_for(*fnode);
            if (fs && fs->placement == PlacementKind::ComputeInline) {
                continue;
            }
            const double w =
                (std::max)(1.0, static_cast<double>(total_node_work_ops(*fnode)));
            active_members.emplace_back(f_idx, w);
            work_sum += w;
        }
        if (active_members.empty() && sink_idx >= 0) {
            active_members.emplace_back(sink_idx, 1.0);
            work_sum = 1.0;
        }

        for (const auto &[f_idx, w] : active_members) {
            const std::string &fname = dag.nodes[f_idx].name;
            double fn_ns = r.wall_time_ns * (w / (std::max)(1.0, work_sum));
            if (f_idx == sink_idx) {
                fn_ns += overhead_ns;
            }
            FuncProfileMetrics &fm = measured[fname];
            fm.func_name = fname;
            fm.time_ns += fn_ns;
            if (f_idx == sink_idx && sink_bytes > 0) {
                fm.memory_peak = static_cast<uint64_t>(sink_bytes);
                fm.memory_total = static_cast<uint64_t>(sink_bytes);
                fm.num_allocs = 1ULL;
            }
            total_measured_ns += fn_ns;
        }
    }

    if (measured.empty() || total_measured_ns <= 0.0) {
        return false;
    }

    out_metrics = std::move(measured);
    if (dlog != nullptr && dlog->bottlenecks.empty()) {
        std::vector<std::pair<std::string, double>> ranked;
        ranked.reserve(out_metrics.size());
        for (const auto &[fn, fm] : out_metrics) {
            ranked.emplace_back(fn, fm.time_ns);
        }
        std::sort(ranked.begin(), ranked.end(),
                  [](const auto &a, const auto &b) { return a.second > b.second; });
        const size_t top_n = (std::min)(size_t{4}, ranked.size());
        for (size_t i = 0; i < top_n; ++i) {
            const FuncNode *fn = dag.find_node(ranked[i].first);
            const FuncScheduleSpec *fs = tree.find_func(ranked[i].first);
            if (!fn || !fs) {
                continue;
            }
            dlog->bottlenecks.push_back(BottleneckFuncEntry{
                fn->name,
                fn->subgraph_id,
                placement_name(fs->placement),
                ranked[i].second * 1e-6,
                100.0 * ranked[i].second / total_measured_ns,
                0.0});
        }
    }
    return true;
}

namespace {

uint64_t single_func_spec_hash(const FuncScheduleSpec &fs) {
    ScheduleTree one;
    one.funcs.push_back(fs);
    return one.structural_hash();
}

Options with_screen_timing(const Options &options) {
    Options out = options;
    out.tuning.search.timing_min_sec =
        (std::min)(options.tuning.search.screen_timing_min_sec, options.tuning.search.timing_min_sec);
    out.tuning.search.gpu_timing_min_sec =
        (std::min)(options.tuning.search.screen_gpu_timing_min_sec, options.tuning.search.gpu_timing_min_sec);
    return out;
}

// True when `r` measured a usable wall-clock time.
bool is_valid_wall(const CandidateRunResult &r) {
    return r.succeeded && r.wall_time_ns > 0.0 && std::isfinite(r.wall_time_ns);
}

// Share of the remaining budget given to one measured batch.
struct BudgetSlice {
    double frac;       // of the budget left after the caller's reserve
    double floor_sec;  // lower bound, even when little or nothing is left
};

constexpr BudgetSlice kGroupWholePipelineSlice{1.0, 0.5};
constexpr BudgetSlice kGroupNotIsolatableSlice{1.0, 0.8};
constexpr BudgetSlice kGroupIsolatedSlice{1.0, 0.6};

double slice_budget(const BudgetTimer &timer, double reserve_sec, BudgetSlice slice) {
    return (std::max)(slice.floor_sec, (timer.remaining_sec() - reserve_sec) * slice.frac);
}

}  // namespace

uint64_t compute_fusion_group_hash(const FuncGraphInfo &dag,
                                   const ScheduleTree &tree,
                                   const Subgraph &group) {
    Fnv1a64 hasher;
    std::unordered_set<std::string> group_names;
    hasher.mix_u64(static_cast<uint64_t>(group.func_indices.size()));
    for (int f_idx : group.func_indices) {
        hasher.mix_i64(f_idx);
        if (const FuncNode *fnode = dag.node_at(f_idx)) {
            group_names.insert(fnode->name);
            if (const FuncScheduleSpec *fs = tree.spec_for(*fnode)) {
                hasher.mix_u64(single_func_spec_hash(*fs));
            }
        } else if (f_idx >= 0 && static_cast<size_t>(f_idx) < tree.funcs.size()) {
            hasher.mix_u64(single_func_spec_hash(tree.funcs[static_cast<size_t>(f_idx)]));
        }
    }

    hasher.mix_u64(static_cast<uint64_t>(group.root_cut_func_indices.size()));
    for (int s_idx : group.root_cut_func_indices) {
        hasher.mix_i64(s_idx);
        hasher.mix_i64(intermediate_sink_bytes(dag, tree, s_idx));
    }

    // Mix any external producer `WrapEdge` / `SplitCone` virtual nodes targeting this group.
    hasher.mix_u64(static_cast<uint64_t>(group.external_producer_indices.size()));
    for (int ext_idx : group.external_producer_indices) {
        hasher.mix_i64(ext_idx);
        const FuncNode *ext_node = dag.node_at(ext_idx);
        const FuncScheduleSpec *ext_spec =
            ext_node != nullptr ? tree.spec_for(*ext_node) :
                                  (ext_idx >= 0 && static_cast<size_t>(ext_idx) < tree.funcs.size() ?
                                       &tree.funcs[static_cast<size_t>(ext_idx)] :
                                       nullptr);
        if (ext_spec == nullptr) {
            continue;
        }
        for (const StagingSpec &vn : ext_spec->stagings) {
            bool targets_group = group_names.count(vn.effective_anchor_func()) > 0;
            if (!targets_group) {
                for (const std::string &cn : vn.consumer_funcs) {
                    if (group_names.count(cn) > 0) {
                        targets_group = true;
                        break;
                    }
                }
            }
            if (targets_group) {
                hasher.mix_i64(static_cast<int64_t>(vn.kind));
                hasher.mix_str(vn.effective_anchor_func());
                hasher.mix_str(vn.compute_at_var);
                hasher.mix_str(vn.store_at_var);
                hasher.mix_i64(static_cast<int64_t>(vn.memory_type));
                hasher.mix_i64(vn.vec_lanes);
                hasher.mix_i64(vn.bx);
                hasher.mix_i64(vn.by);
            }
        }
    }

    return hasher.state;
}

// -----------------------------------------------------------------------------
// GroupEvaluator
// -----------------------------------------------------------------------------

GroupEvaluator::GroupEvaluator(const Pipeline &pipeline,
                               const FuncGraphInfo &dag,
                               const Target &target,
                               const HardwareModel &hw_model,
                               const Options &options,
                               SurrogateModel *surrogate,
                               const TraceReport *trace)
    : pipeline_(pipeline), dag_(dag), target_(target), hw_model_(hw_model),
      group_options_(with_screen_timing(options)), surrogate_(surrogate), trace_(trace) {
}

std::vector<CostEvaluation> GroupEvaluator::evaluate_batch(
    const std::vector<ScheduleTree> &candidates,
    BudgetTimer &timer,
    double reserve_sec,
    int &total_evals) {
    std::vector<CostEvaluation> results(candidates.size());
    if (candidates.empty()) {
        return results;
    }

    TraceReport empty_trace;
    const TraceReport &trace_ref = trace_ != nullptr ? *trace_ : empty_trace;
    const double alloc_ns_per_b = hw_model_.costs.alloc_ns_per_byte;
    const double gpu_launch_ns = hw_model_.caps.is_gpu ? hw_model_.costs.launch_or_barrier_ns : 0.0;

    for (size_t ci = 0; ci < candidates.size(); ++ci) {
        if (timer.expired(reserve_sec + 0.25)) {
            break;
        }
        const ScheduleTree &cand = candidates[ci];
        FuncGraphInfo gdag = dag_;
        gdag.subgraphs = partition_into_groups(dag_, cand);
        if (gdag.subgraphs.empty()) {
            continue;
        }

        // Single-group candidate: evaluate whole pipeline directly and memoize its single group.
        if (gdag.subgraphs.size() == 1) {
            const uint64_t gh = compute_fusion_group_hash(dag_, cand, gdag.subgraphs[0]);
            if (auto hit = cache_.find(gh); hit != cache_.end()) {
                ++cache_hits_;
                if (hit->second.succeeded) {
                    results[ci] = {true, hit->second.wall_ns + gpu_launch_ns};
                }
                continue;
            }
            ++cache_misses_;
            const std::vector<CandidateRunResult> r = evaluate_candidates_batch(
                pipeline_, {cand}, dag_, target_, hw_model_.raw_profile, group_options_,
                /*collect_profile_counters=*/false, slice_budget(timer, reserve_sec, kGroupWholePipelineSlice));
            ++total_evals;
            const bool ok = !r.empty() && is_valid_wall(r[0]);
            CachedGroupEntry entry;
            entry.succeeded = ok;
            entry.wall_ns = ok ? r[0].wall_time_ns : 0.0;
            cache_[gh] = entry;
            if (entry.succeeded && entry.wall_ns > 0.0) {
                if (surrogate_ != nullptr) {
                    surrogate_->record_subgraph_wall_observation(
                        cand, dag_, trace_ref, gdag.subgraphs[0], hw_model_,
                        group_options_.tuning.pruner, entry.wall_ns);
                }
                results[ci] = {true, entry.wall_ns};
            }
            continue;
        }

        bool all_isolatable = true;
        std::vector<uint64_t> g_hashes(gdag.subgraphs.size(), 0);
        for (size_t gi = 0; gi < gdag.subgraphs.size(); ++gi) {
            g_hashes[gi] = compute_fusion_group_hash(dag_, cand, gdag.subgraphs[gi]);
            if (cache_.find(g_hashes[gi]) == cache_.end() &&
                !can_isolate_subgraph(pipeline_, gdag, cand, static_cast<int>(gi),
                                      target_, hw_model_.raw_profile, group_options_.tuning)) {
                all_isolatable = false;
                break;
            }
        }

        if (!all_isolatable) {
            const std::vector<CandidateRunResult> r = evaluate_candidates_batch(
                pipeline_, {cand}, dag_, target_, hw_model_.raw_profile, group_options_,
                /*collect_profile_counters=*/false, slice_budget(timer, reserve_sec, kGroupNotIsolatableSlice));
            ++total_evals;
            if (!r.empty() && is_valid_wall(r[0])) {
                results[ci] = {true, r[0].wall_time_ns};
            }
            continue;
        }

        bool all_ok = true;
        double predicted_ns = 0.0;
        for (size_t gi = 0; gi < gdag.subgraphs.size(); ++gi) {
            const uint64_t gh = g_hashes[gi];
            auto it = cache_.find(gh);
            if (it != cache_.end()) {
                ++cache_hits_;
            } else {
                if (timer.expired(reserve_sec + 0.2)) {
                    all_ok = false;
                    break;
                }
                ++cache_misses_;
                int64_t interm_bytes = 0;
                for (int s : gdag.subgraphs[gi].root_cut_func_indices) {
                    interm_bytes += intermediate_sink_bytes(dag_, cand, s);
                }
                const std::vector<CandidateRunResult> gr = evaluate_candidates_batch(
                    pipeline_, {cand}, gdag, target_, hw_model_.raw_profile, group_options_,
                    /*collect_profile_counters=*/false, slice_budget(timer, reserve_sec, kGroupIsolatedSlice),
                    /*isolated_subgraph_id=*/static_cast<int>(gi),
                    /*enforce_batch_hard_cap=*/true);
                ++total_evals;
                CachedGroupEntry entry;
                entry.intermediate_bytes = interm_bytes;
                if (!gr.empty() && is_valid_wall(gr[0])) {
                    entry.succeeded = true;
                    entry.wall_ns = gr[0].wall_time_ns;
                }
                if (entry.succeeded && entry.wall_ns > 0.0 && surrogate_ != nullptr) {
                    surrogate_->record_subgraph_wall_observation(
                        cand, dag_, trace_ref, gdag.subgraphs[gi], hw_model_,
                        group_options_.tuning.pruner, entry.wall_ns);
                }
                it = cache_.emplace(gh, entry).first;
            }

            if (!it->second.succeeded) {
                all_ok = false;
                break;
            }
            predicted_ns += it->second.wall_ns +
                            static_cast<double>(it->second.intermediate_bytes) * alloc_ns_per_b +
                            gpu_launch_ns;
        }

        if (all_ok && predicted_ns > 0.0) {
            // Subtract one launch so single-dispatch vs N-dispatch scales identically to `GroupingMeasurement`.
            results[ci] = {true, std::max(1.0, predicted_ns - gpu_launch_ns)};
        }
    }

    return results;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
