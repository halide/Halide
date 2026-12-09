#include "GroupExperiments.h"

#include "GroupEval.h"
#include "HardwareCalibration.h"
#include "JsonParser.h"
#include "Legality.h"
#include "SandboxedRunner.h"

#include "ASLog.h"

#include <algorithm>
#include <fstream>
#include <functional>
#include <random>
#include <set>
#include <sstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Gives a Func its own group: computed at root with default storage and a legal standalone loop
// nest on CPU (vectorized + parallel) or GPU (`.gpu_tile(...)` over blocks and threads).
void promote_to_root(FuncScheduleSpec &spec,
                     const FuncNode &node,
                     const Target &target,
                     const HardwareProfile &hw) {
    const int orig_idx = spec.func_index;
    const std::string orig_name = spec.func_name;
    spec = build_safe_root_func_spec(node, nullptr, target, hw);
    spec.func_index = orig_idx;
    if (!orig_name.empty()) {
        spec.func_name = orig_name;
    }
}

}  // namespace

double GroupingMeasurement::sum_group_ms() const {
    double total = 0.0;
    for (const GroupMeasurement &g : groups) {
        total += g.wall_ms;
    }
    return total;
}

double GroupingMeasurement::predicted_whole_ms() const {
    double total = sum_group_ms();
    for (const GroupMeasurement &g : groups) {
        total += alloc_ns_per_byte * static_cast<double>(g.intermediate_bytes) * 1e-6;
        if (g.intermediate_bytes > 0) {
            total += gpu_launch_ns * 1e-6;
        }
    }
    return total;
}

bool GroupingMeasurement::all_groups_succeeded() const {
    return std::all_of(groups.begin(), groups.end(),
                       [](const GroupMeasurement &g) { return g.succeeded; });
}

void run_time_experiment(const Pipeline &pipeline,
                         const FuncGraphInfo &dag,
                         const ScheduleTree &tree,
                         const Target &target,
                         const HardwareProfile &hw,
                         const Options &options,
                         int rounds,
                         const std::string &out_path) {
    bool ok = false;
    double best_ms = 0.0;
    double compile_sec = 0.0;
    std::string error;
    for (int r = 0; r < (std::max)(1, rounds); ++r) {
        const CandidateRunResult res = evaluate_candidate_in_process(
            pipeline, tree, dag, target, hw, options, /*collect_profile_counters=*/false);
        if (!res.succeeded) {
            error = res.error_message;
            continue;
        }
        const double ms = res.wall_time_ns * 1e-6;
        best_ms = ok ? (std::min)(best_ms, ms) : ms;
        compile_sec = ok ? (std::min)(compile_sec, res.compile_sec) : res.compile_sec;
        ok = true;
    }
    int64_t bytes = 0;
    int groups = 0;
    for (const Subgraph &g : partition_into_groups(dag, tree)) {
        ++groups;
        for (int s : g.root_cut_func_indices) {
            bytes += intermediate_sink_bytes(dag, tree, s);
        }
    }
    const double alloc_ms = intermediate_alloc_ns_per_byte(target) * static_cast<double>(bytes) * 1e-6;
    aslog(1) << "ProfileGuided [time]: " << (ok ? std::to_string(best_ms) + " ms" : "FAILED: " + error)
             << ", compile " << compile_sec << " s, " << groups << " groups, intermediates "
             << bytes / (1024 * 1024) << " MB (~" << alloc_ms << " ms to allocate)\n";
    std::ofstream ofs(out_path, std::ios::out | std::ios::trunc);
    user_assert(ofs.good()) << "ProfileGuided: cannot write experiment output '" << out_path << "'\n";
    ofs << "{\"ok\": " << (ok ? "true" : "false") << ", \"wall_ms\": " << best_ms
        << ", \"compile_sec\": " << compile_sec << ", \"groups\": " << groups
        << ", \"intermediate_bytes\": " << bytes << ", \"alloc_ms\": " << alloc_ms
        << ", \"error\": \"" << json_escape(error.substr(0, 300)) << "\"}\n";
}

GroupingMeasurement measure_grouping(const Pipeline &pipeline,
                                     const FuncGraphInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     const std::string &label,
                                     int rounds) {
    GroupingMeasurement m;
    m.label = label;
    m.alloc_ns_per_byte = intermediate_alloc_ns_per_byte(target);
    m.gpu_launch_ns = gpu_kernel_launch_ns(target);
    FuncGraphInfo gdag = dag;
    gdag.subgraphs = partition_into_groups(dag, tree);
    for (const Subgraph &g : gdag.subgraphs) {
        GroupMeasurement gm;
        for (int s : g.root_cut_func_indices) {
            gm.sinks.push_back(dag.nodes[s].name);
            gm.intermediate_bytes += intermediate_sink_bytes(dag, tree, s);
        }
        gm.num_funcs = static_cast<int>(g.func_indices.size());
        if (!can_isolate_subgraph(pipeline, gdag, tree, g.id, target, hw, options.tuning)) {
            gm.error = "not isolatable";
        }
        m.groups.push_back(std::move(gm));
    }

    // Keeps the fastest of `rounds` measurements; interleaving the whole pipeline with its groups
    // in every round keeps load from other processes from biasing whole against sum-of-groups.
    auto record = [](const CandidateRunResult &r, bool first, bool *ok, double *ms, double *compile,
                     std::string *error) {
        if (!r.succeeded) {
            if (first) {
                *error = r.error_message;
            }
            return;
        }
        const double t = r.wall_time_ns * 1e-6;
        *ms = *ok ? (std::min)(*ms, t) : t;
        *compile = *ok ? (std::min)(*compile, r.compile_sec) : r.compile_sec;
        *ok = true;
        error->clear();
    };
    for (int round = 0; round < (std::max)(1, rounds); ++round) {
        record(evaluate_candidate_in_process(pipeline, tree, dag, target, hw, options,
                                             /*collect_profile_counters=*/false),
               round == 0, &m.whole_succeeded, &m.whole_ms, &m.whole_compile_sec, &m.whole_error);
        for (size_t gi = 0; gi < gdag.subgraphs.size(); ++gi) {
            GroupMeasurement &gm = m.groups[gi];
            if (gm.error == "not isolatable") {
                continue;
            }
            record(evaluate_candidate_in_process(pipeline, tree, gdag, target, hw, options,
                                                 /*collect_profile_counters=*/false,
                                                 static_cast<int>(gi)),
                   round == 0, &gm.succeeded, &gm.wall_ms, &gm.compile_sec, &gm.error);
        }
    }
    return m;
}

void run_group_additivity_experiment(const Pipeline &pipeline,
                                     const FuncGraphInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     int num_variants,
                                     const std::string &out_path) {
    std::vector<std::pair<std::string, ScheduleTree>> groupings{{"base", tree}};
    if (num_variants > 0) {
        const std::vector<int> sink = group_sinks(dag, tree);
        std::set<std::string> hosts;
        for (const FuncScheduleSpec &spec : tree.funcs) {
            hosts.insert(spec.compute_at_func);
            hosts.insert(spec.store_at_func);
            for (const VirtualStageSpec &vn : spec.virtual_nodes) {
                hosts.insert(vn.effective_anchor_func());
            }
        }
        std::vector<int> promotable;
        for (const FuncNode &node : dag.nodes) {
            const int i = node.topo_index;
            // A Func can leave its group only if none of its producers, looking through inlined
            // ones, is computed inside the group's loops (it could no longer be placed around it).
            std::function<bool(const FuncNode &)> producers_outside = [&](const FuncNode &n) {
                return std::all_of(n.producers.begin(), n.producers.end(), [&](const std::string &pname) {
                    const FuncNode *p = dag.find_node(pname);
                    if (p == nullptr || sink[p->topo_index] == p->topo_index) {
                        return true;
                    }
                    return sink[p->topo_index] == kInlinedIntoGroups && producers_outside(*p);
                });
            };
            if (sink[i] != i && producers_outside(node) && !node.is_extern && !node.is_wrapper &&
                !hosts.count(node.name) &&
                !node.stages.empty() && node.stages[0].is_pure &&
                tree.find_func(node.name) != nullptr) {
                promotable.push_back(i);
            }
        }
        std::mt19937_64 rng(options.seed);
        std::set<uint64_t> seen{tree.structural_hash()};
        for (int attempt = 0; attempt < num_variants * 4 &&
                              static_cast<int>(groupings.size()) <= num_variants &&
                              !promotable.empty();
             ++attempt) {
            ScheduleTree variant = tree;
            const int k = 1 + static_cast<int>(rng() % 3);
            std::string label = "promote";
            for (int j = 0; j < k; ++j) {
                const FuncNode &node = dag.nodes[promotable[rng() % promotable.size()]];
                promote_to_root(*variant.find_func(node.name), node, target, hw);
                label += ":" + node.name;
            }
            apply_hardware_binding_and_legality(variant, dag, nullptr, target, hw, options.tuning.grammar);
            if (seen.insert(variant.structural_hash()).second) {
                groupings.emplace_back(label, std::move(variant));
            }
        }
    }

    std::ostringstream os;
    os << "{\n  \"target\": \"" << json_escape(target.to_string()) << "\",\n  \"groupings\": [\n";
    for (size_t gi = 0; gi < groupings.size(); ++gi) {
        const GroupingMeasurement m = measure_grouping(
            pipeline, dag, groupings[gi].second, target, hw, options, groupings[gi].first,
            options.experiment_rounds);
        aslog(1) << "ProfileGuided [G1]: " << m.label << " whole="
                 << (m.whole_succeeded ? std::to_string(m.whole_ms) + " ms" : "FAILED")
                 << ", sum(groups)="
                 << (m.all_groups_succeeded() ? std::to_string(m.sum_group_ms()) + " ms" : "FAILED")
                 << ", predicted=" << m.predicted_whole_ms() << " ms over " << m.groups.size()
                 << " groups\n";
        os << "    {\"label\": \"" << json_escape(m.label) << "\", \"whole_ok\": "
           << (m.whole_succeeded ? "true" : "false") << ", \"whole_ms\": " << m.whole_ms
           << ", \"whole_compile_sec\": " << m.whole_compile_sec
           << ", \"alloc_ns_per_byte\": " << m.alloc_ns_per_byte
           << ", \"gpu_launch_ns\": " << m.gpu_launch_ns
           << ", \"predicted_ms\": " << m.predicted_whole_ms()
           << ", \"whole_error\": \"" << json_escape(m.whole_error.substr(0, 200)) << "\""
           << ", \"groups\": [\n";
        for (size_t k = 0; k < m.groups.size(); ++k) {
            const GroupMeasurement &g = m.groups[k];
            os << "      {\"sinks\": [";
            for (size_t s = 0; s < g.sinks.size(); ++s) {
                os << (s ? ", " : "") << "\"" << json_escape(g.sinks[s]) << "\"";
            }
            os << "], \"num_funcs\": " << g.num_funcs << ", \"ok\": " << (g.succeeded ? "true" : "false")
               << ", \"wall_ms\": " << g.wall_ms << ", \"compile_sec\": " << g.compile_sec
               << ", \"intermediate_bytes\": " << g.intermediate_bytes
               << ", \"error\": \"" << json_escape(g.error.substr(0, 200)) << "\"}"
               << (k + 1 < m.groups.size() ? "," : "") << "\n";
        }
        os << "    ]}" << (gi + 1 < groupings.size() ? "," : "") << "\n";
    }
    os << "  ]\n}\n";
    std::ofstream ofs(out_path, std::ios::out | std::ios::trunc);
    user_assert(ofs.good()) << "ProfileGuided: cannot write experiment output '" << out_path << "'\n";
    ofs << os.str();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
