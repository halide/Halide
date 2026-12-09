#include "GroupEval.h"

#include "FuncQueries.h"
#include "HardwareCalibration.h"
#include "HardwareModel.h"
#include "SandboxedRunner.h"
#include "ScheduleNames.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

std::vector<int> group_sinks(const FuncGraphInfo &dag, const ScheduleTree &tree) {
    const int n = static_cast<int>(dag.nodes.size());
    std::vector<int> sink(n, -2);
    std::function<int(int, int)> resolve = [&](int i, int depth) -> int {
        if (sink[i] != -2) {
            return sink[i];
        }
        const FuncNode &node = dag.nodes[i];
        const FuncScheduleSpec *spec = tree.find_func(node.name);
        int s = i;
        if (node.is_output || node.is_extern || spec == nullptr) {
            s = (spec == nullptr && node.is_wrapper && node.producers.empty()) ? kInlinedIntoGroups : i;
        } else if (spec->placement == PlacementKind::ComputeInline) {
            s = kInlinedIntoGroups;
        } else if (spec->placement == PlacementKind::ComputeAt ||
                   spec->placement == PlacementKind::StoreAtComputeAt) {
            const FuncNode *host = dag.find_node(spec->compute_at_func);
            if (host != nullptr && depth < n) {
                s = resolve(host->topo_index, depth + 1);
            }
        }
        sink[i] = s;
        return s;
    };
    for (int i = 0; i < n; ++i) {
        resolve(i, 0);
    }
    return sink;
}

std::vector<Subgraph> partition_into_groups(const FuncGraphInfo &dag, const ScheduleTree &tree) {
    const std::vector<int> sink = group_sinks(dag, tree);
    std::vector<Subgraph> groups;
    for (int s = 0; s < static_cast<int>(dag.nodes.size()); ++s) {
        if (sink[s] != s) {
            continue;
        }
        Subgraph g;
        g.id = static_cast<int>(groups.size());
        g.root_cut_func_indices.push_back(s);
        std::set<int> funcs;
        std::set<int> externals;
        std::vector<int> stack;
        for (int i = 0; i < static_cast<int>(dag.nodes.size()); ++i) {
            if (sink[i] == s) {
                funcs.insert(i);
                stack.push_back(i);
            }
        }
        while (!stack.empty()) {
            const int i = stack.back();
            stack.pop_back();
            for (const std::string &pname : dag.nodes[i].producers) {
                const FuncNode *p = dag.find_node(pname);
                if (p == nullptr) {
                    continue;
                }
                const int pi = p->topo_index;
                if (sink[pi] == s) {
                    continue;
                }
                if (sink[pi] == kInlinedIntoGroups) {
                    if (funcs.insert(pi).second) {
                        stack.push_back(pi);
                    }
                } else {
                    externals.insert(sink[pi]);
                }
            }
        }
        g.func_indices.assign(funcs.begin(), funcs.end());
        g.external_producer_indices.assign(externals.begin(), externals.end());
        groups.push_back(std::move(g));
    }
    return groups;
}

int64_t intermediate_sink_bytes(const FuncGraphInfo &dag, const ScheduleTree &tree, int sink_index) {
    const FuncNode &sink = dag.nodes[sink_index];
    const FuncScheduleSpec *spec = tree.find_func(sink.name);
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
            if (f_idx < 0 || f_idx >= static_cast<int>(dag.nodes.size())) {
                continue;
            }
            const FuncScheduleSpec *fs = tree.find_func(dag.nodes[f_idx].name);
            if (fs && fs->placement == PlacementKind::ComputeInline) {
                continue;
            }
            const double w =
                (std::max)(1.0, static_cast<double>(total_node_work_ops(dag.nodes[f_idx])));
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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
