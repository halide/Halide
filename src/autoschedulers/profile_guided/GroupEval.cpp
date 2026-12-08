#include "GroupEval.h"

#include "JsonParser.h"
#include "SandboxedRunner.h"

#include "ASLog.h"
#include "halide_benchmark.h"

#include <algorithm>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr int kInlined = -1;

// Index of the group sink each Func is realized under, or `kInlined`.
std::vector<int> compute_sinks(const DAGInfo &dag, const ScheduleTree &tree) {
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
            s = (spec == nullptr && node.is_wrapper && node.producers.empty()) ? kInlined : i;
        } else if (spec->placement == PlacementKind::ComputeInline) {
            s = kInlined;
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

// Gives a Func its own group: computed at root with default storage and a plain loop nest
// (innermost dimension vectorized, outermost parallel) instead of loops tuned for its old site.
void promote_to_root(FuncScheduleSpec &spec, const FuncNode &node, const Target &target) {
    spec.placement = PlacementKind::ComputeRoot;
    spec.compute_at_func.clear();
    spec.compute_at_var.clear();
    spec.store_at_func.clear();
    spec.store_at_var.clear();
    spec.hoist_storage = false;
    spec.async_producer = false;
    spec.fold_storage.reset();
    spec.bound_extents.clear();
    spec.memory_type = MemoryType::Auto;
    spec.compute_with_func.clear();
    spec.compute_with_var.clear();
    spec.virtual_nodes.clear();
    spec.specializations.clear();
    spec.param_guards.clear();

    const std::vector<std::string> &args = node.func.args();
    StageScheduleSpec st;
    if (!args.empty()) {
        const Type t = node.output_types.empty() ? Float(32) : node.output_types[0];
        const int lanes = (std::max)(1, target.natural_vector_size(t));
        st.splits.push_back({args[0], "pg_g1_xo", "pg_g1_xi", lanes, TailStrategy::GuardWithIf, false});
        st.bindings.push_back({"pg_g1_xi", LoopAnnotation::Vectorize, false});
        if (args.size() >= 2) {
            st.bindings.push_back({args.back(), LoopAnnotation::Parallel, false});
        }
    }
    spec.stages.assign(1, std::move(st));
}

}  // namespace

std::vector<Subgraph> partition_into_groups(const DAGInfo &dag, const ScheduleTree &tree) {
    const std::vector<int> sink = compute_sinks(dag, tree);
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
                if (sink[pi] == kInlined) {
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
    }
    return total;
}

double intermediate_alloc_ns_per_byte(const Target &target) {
    if (target.has_gpu_feature()) {
        return 0.0;
    }
    static std::mutex mutex;
    static std::map<std::string, double> cache;
    std::lock_guard<std::mutex> lock(mutex);
    const std::string key = target.to_string();
    auto it = cache.find(key);
    if (it != cache.end()) {
        return it->second;
    }
    // A pointwise uint16 pass over 8 MB costs ~0.15 ms; as an intermediate it costs that plus the
    // allocation, so (producer + consumer) - consumer - producer-into-reused-buffer isolates it.
    const int w = 1600, h = 2624;
    Buffer<uint16_t> in(w, h), out(w, h);
    in.fill(1);
    ImageParam ip(UInt(16), 2, "pg_alloc_in");
    ip.set(in);
    Var x("x"), y("y"), yo("yo"), yi("yi");
    auto sched = [&](Func f) { f.split(y, yo, yi, 64).parallel(yo).vectorize(x, 16); };
    Func single("pg_alloc_single"), tmp("pg_alloc_tmp"), pair("pg_alloc_pair");
    single(x, y) = ip(x, y) + 1;
    tmp(x, y) = ip(x, y) + 1;
    pair(x, y) = tmp(x, y) + 1;
    sched(single);
    sched(pair);
    tmp.compute_root();
    sched(tmp);
    const Target jit_target = target.without_feature(Target::Profile).without_feature(Target::NoRuntime);
    single.compile_jit(jit_target);
    pair.compile_jit(jit_target);
    Tools::BenchmarkConfig cfg;
    cfg.min_time = 0.2;
    const double t_single = Tools::benchmark([&]() { single.realize(out, jit_target); }, cfg).wall_time;
    const double t_pair = Tools::benchmark([&]() { pair.realize(out, jit_target); }, cfg).wall_time;
    const double ns_per_byte =
        (std::max)(0.0, (t_pair - 2.0 * t_single) * 1e9 / (static_cast<double>(w) * h * sizeof(uint16_t)));
    cache[key] = ns_per_byte;
    return ns_per_byte;
}

double sustained_stencil_gops(const Target &target) {
    if (target.has_gpu_feature()) {
        return 0.0;
    }
    static std::mutex mutex;
    static std::map<std::string, double> cache;
    std::lock_guard<std::mutex> lock(mutex);
    const std::string key = target.to_string();
    auto it = cache.find(key);
    if (it != cache.end()) {
        return it->second;
    }
    // A 4 MB float input stays in the last-level cache, so the stencil is compute-bound.
    const int w = 1024, h = 1024;
    Buffer<float> in(w + 2, h + 2), out(w, h);
    in.fill(1.0f);
    ImageParam ip(Float(32), 2, "pg_gops_in");
    ip.set(in);
    Var x("x"), y("y"), yo("yo"), yi("yi");
    Func stencil("pg_gops_stencil");
    Expr sum;
    for (int dy = 0; dy < 3; ++dy) {
        for (int dx = 0; dx < 3; ++dx) {
            Expr tap = ip(x + dx, y + dy) * (1.0f + 0.125f * (3 * dy + dx));
            sum = sum.defined() ? sum + tap : tap;
        }
    }
    stencil(x, y) = sum;
    const Target jit_target = target.without_feature(Target::Profile).without_feature(Target::NoRuntime);
    stencil.split(y, yo, yi, 16).parallel(yo).vectorize(x, jit_target.natural_vector_size<float>() * 2);
    stencil.compile_jit(jit_target);
    Tools::BenchmarkConfig cfg;
    cfg.min_time = 0.1;
    const double t = Tools::benchmark([&]() { stencil.realize(out, jit_target); }, cfg).wall_time;
    // 9 loads, 9 multiplies, 8 adds per point.
    const double gops = t > 0.0 ? 26.0 * w * h / (t * 1e9) : 0.0;
    cache[key] = gops;
    return gops;
}

bool GroupingMeasurement::all_groups_succeeded() const {
    return std::all_of(groups.begin(), groups.end(),
                       [](const GroupMeasurement &g) { return g.succeeded; });
}

int64_t intermediate_sink_bytes(const DAGInfo &dag, const ScheduleTree &tree, int sink_index) {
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
    for (int64_t e : round_up_computed_extents(*spec, sink.func.args(), required)) {
        bytes *= e;
    }
    return bytes;
}

void run_time_experiment(const Pipeline &pipeline,
                         const DAGInfo &dag,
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
                                     const DAGInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     const std::string &label,
                                     int rounds) {
    GroupingMeasurement m;
    m.label = label;
    m.alloc_ns_per_byte = intermediate_alloc_ns_per_byte(target);
    DAGInfo gdag = dag;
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
                                     const DAGInfo &dag,
                                     const ScheduleTree &tree,
                                     const Target &target,
                                     const HardwareProfile &hw,
                                     const Options &options,
                                     int num_variants,
                                     const std::string &out_path) {
    std::vector<std::pair<std::string, ScheduleTree>> groupings{{"base", tree}};
    if (!target.has_gpu_feature() && num_variants > 0) {
        // Promotion leaves a Func's loops serial; on GPU that would move it to the host.
        const std::vector<int> sink = compute_sinks(dag, tree);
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
                    return sink[p->topo_index] == kInlined && producers_outside(*p);
                });
            };
            if (sink[i] != i && producers_outside(node) && !node.is_extern && !node.is_wrapper &&
                !hosts.count(node.name) &&
                node.func.has_pure_definition() && node.func.updates().empty() &&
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
                promote_to_root(*variant.find_func(node.name), node, target);
                label += ":" + node.name;
            }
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
