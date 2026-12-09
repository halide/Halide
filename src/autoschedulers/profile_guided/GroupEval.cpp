#include "GroupEval.h"

#include "Helpers.h"
#include "JsonParser.h"
#include "Legality.h"
#include "RecomputeOrStore.h"
#include "Reduction.h"
#include "SandboxedRunner.h"
#include "Tiling.h"
#include "WorkModel.h"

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
std::vector<int> compute_sinks(const FuncGraphInfo &dag, const ScheduleTree &tree) {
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

std::vector<Subgraph> partition_into_groups(const FuncGraphInfo &dag, const ScheduleTree &tree) {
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
        if (g.intermediate_bytes > 0) {
            total += gpu_launch_ns * 1e-6;
        }
    }
    return total;
}

namespace {

struct GPUAllocationAndLaunchProbe {
    double launch_ns = 0.0;
    double alloc_ns_per_byte = 0.0;
};

GPUAllocationAndLaunchProbe probe_gpu_launch_and_alloc(const Target &target) {
    if (!target.has_gpu_feature() || !can_host_jit_execute(target)) {
        return {};
    }
    static std::mutex mutex;
    static std::map<std::string, GPUAllocationAndLaunchProbe> cache;
    std::lock_guard<std::mutex> lock(mutex);
    const std::string key = target.to_string();
    auto it = cache.find(key);
    if (it != cache.end()) {
        return it->second;
    }

    GPUAllocationAndLaunchProbe out;
    try {
        const Target jit_target =
            target.without_feature(Target::Profile).without_feature(Target::NoRuntime);
        auto measure_delta_ns = [&](int w, int h, double min_sec) -> double {
            Buffer<uint16_t> in(w, h), res(w, h);
            in.fill(1);
            in.set_host_dirty();
            ImageParam ip(UInt(16), 2, "pg_gpu_probe_in");
            ip.set(in);
            Var x("x"), y("y"), xi("xi"), yi("yi");
            auto sched = [&](Func f) { f.gpu_tile(x, y, xi, yi, 32, 8); };
            Func single("pg_gpu_single"), tmp("pg_gpu_tmp"), pair("pg_gpu_pair");
            single(x, y) = ip(x, y) + uint16_t(1);
            tmp(x, y) = ip(x, y) + uint16_t(1);
            pair(x, y) = tmp(x, y) + uint16_t(1);
            sched(single);
            sched(pair);
            tmp.compute_root();
            sched(tmp);
            single.compile_jit(jit_target);
            pair.compile_jit(jit_target);
            single.realize(res, jit_target);
            res.device_sync();
            pair.realize(res, jit_target);
            res.device_sync();
            Tools::BenchmarkConfig cfg;
            cfg.min_time = min_sec;
            cfg.max_time = 2.0 * min_sec;
            const double t_single = Tools::benchmark(
                                        [&]() {
                                            single.realize(res, jit_target);
                                            res.device_sync();
                                        },
                                        cfg)
                                        .wall_time;
            const double t_pair = Tools::benchmark(
                                      [&]() {
                                          pair.realize(res, jit_target);
                                          res.device_sync();
                                      },
                                      cfg)
                                      .wall_time;
            // Notice `t_single` includes one `device_sync()` and `t_pair` includes one `device_sync()`
            // with 2 dispatches; `t_pair - t_single` isolates 1 extra kernel launch + intermediate
            // allocation + intermediate read/write traffic (negligible at 64x64 = 8 KB).
            return (std::max)(0.0, (t_pair - t_single) * 1e9);
        };

        const double small_delta_ns = measure_delta_ns(64, 64, 0.06);
        const int big_w = 1600, big_h = 2624;
        const double big_bytes = static_cast<double>(big_w) * big_h * sizeof(uint16_t);
        const double big_delta_ns = measure_delta_ns(big_w, big_h, 0.08);
        out.launch_ns = (std::max)(1000.0, small_delta_ns);
        // Subtract the small-grid launch delta and a conservative ~200 GB/s unified/VRAM streaming
        // pass (`2 * bytes / 200`) to isolate per-call device buffer allocation overhead.
        const double est_rw_ns = (2.0 * big_bytes) / 200.0;
        out.alloc_ns_per_byte =
            (std::max)(0.0, (big_delta_ns - out.launch_ns - est_rw_ns) / big_bytes);
    } catch (...) {
    }

    cache[key] = out;
    return out;
}

}  // namespace

double gpu_kernel_launch_ns(const Target &target) {
    if (!target.has_gpu_feature()) {
        return 0.0;
    }
    return probe_gpu_launch_and_alloc(target).launch_ns;
}

double intermediate_alloc_ns_per_byte(const Target &target) {
    if (target.has_gpu_feature()) {
        return probe_gpu_launch_and_alloc(target).alloc_ns_per_byte;
    }
    static std::mutex mutex;
    static std::map<std::string, double> cache;
    std::lock_guard<std::mutex> lock(mutex);
    const std::string key = target.to_string();
    auto it = cache.find(key);
    if (it != cache.end()) {
        return it->second;
    }
    if (!can_host_jit_execute(target)) {
        cache[key] = 0.0;
        return 0.0;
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
    static std::mutex mutex;
    static std::map<std::string, double> cache;
    std::lock_guard<std::mutex> lock(mutex);
    const std::string key = target.to_string();
    auto it = cache.find(key);
    if (it != cache.end()) {
        return it->second;
    }
    if (!can_host_jit_execute(target)) {
        cache[key] = 0.0;
        return 0.0;
    }
    // A 4 MB float input stays in LLC/SLC, so the stencil measures sustained compute+load throughput.
    const int w = 1024, h = 1024;
    Buffer<float> in(w + 2, h + 2), out(w, h);
    in.fill(1.0f);
    in.set_host_dirty();
    ImageParam ip(Float(32), 2, "pg_gops_in");
    ip.set(in);
    Var x("x"), y("y"), yo("yo"), yi("yi"), xi("xi");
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
    if (jit_target.has_gpu_feature()) {
        stencil.gpu_tile(x, y, xi, yi, 32, 8);
    } else {
        stencil.split(y, yo, yi, 16).parallel(yo).vectorize(x, jit_target.natural_vector_size<float>() * 2);
    }
    double gops = 0.0;
    try {
        stencil.compile_jit(jit_target);
        if (jit_target.has_gpu_feature()) {
            stencil.realize(out, jit_target);
            out.device_sync();
        }
        Tools::BenchmarkConfig cfg;
        cfg.min_time = 0.08;
        cfg.max_time = 0.20;
        const double t = Tools::benchmark(
                             [&]() {
                                 stencil.realize(out, jit_target);
                                 if (jit_target.has_gpu_feature()) {
                                     out.device_sync();
                                 }
                             },
                             cfg)
                             .wall_time;
        // 9 loads, 9 multiplies, 8 adds per point.
        gops = t > 0.0 ? 26.0 * w * h / (t * 1e9) : 0.0;
    } catch (...) {
    }
    cache[key] = gops;
    return gops;
}

bool GroupingMeasurement::all_groups_succeeded() const {
    return std::all_of(groups.begin(), groups.end(),
                       [](const GroupMeasurement &g) { return g.succeeded; });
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
    for (int64_t e : round_up_computed_extents(*spec, sink.func.args(), required)) {
        bytes *= e;
    }
    return bytes;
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
                node.func.has_pure_definition() &&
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
    const double launch_ns =
        target.has_gpu_feature() ?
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
            const char *pl_str = "ComputeRoot";
            if (fs->placement == PlacementKind::ComputeAt) {
                pl_str = "ComputeAt";
            } else if (fs->placement == PlacementKind::StoreAtComputeAt) {
                pl_str = "StoreAtComputeAt";
            } else if (fs->placement == PlacementKind::ComputeInline) {
                pl_str = "ComputeInline";
            }
            dlog->bottlenecks.push_back(BottleneckFuncEntry{
                fn->name,
                fn->subgraph_id,
                pl_str,
                ranked[i].second * 1e-6,
                100.0 * ranked[i].second / total_measured_ns,
                0.0});
        }
    }
    return true;
}

std::vector<ScheduleTree> generate_group_structural_candidates(const FuncGraphInfo &dag,
                                                               const TraceReport *trace,
                                                               const ScheduleTree &base_tree,
                                                               const Target &target,
                                                               const HardwareProfile &hw,
                                                               const TuningConfig &tuning) {
    std::vector<ScheduleTree> out;
    std::set<uint64_t> seen{base_tree.structural_hash()};
    const bool is_gpu = target.has_gpu_feature();
    const std::vector<int> sink = compute_sinks(dag, base_tree);

    auto emit_cand = [&](ScheduleTree cand) {
        apply_hardware_binding_and_legality(cand, dag, trace, target, hw, tuning.grammar);
        if (seen.insert(cand.structural_hash()).second) {
            out.push_back(std::move(cand));
        }
    };

    auto find_host_anchors = [&](const FuncNode &host_node,
                                 std::string *outer_anchor,
                                 std::string *inner_anchor) -> bool {
        outer_anchor->clear();
        inner_anchor->clear();
        const FuncScheduleSpec *hspec = base_tree.find_func(host_node.name);
        if (!hspec || hspec->placement != PlacementKind::ComputeRoot || hspec->stages.empty()) {
            return false;
        }
        const SimulatedStage sim = simulate_stage_loops(host_node, trace, hspec->stages[0]);
        if (!sim.valid || sim.inner_to_outer.empty()) {
            return false;
        }
        if (is_gpu) {
            for (const SimulatedLoop &sl : sim.inner_to_outer) {
                if (sl.annotation == LoopAnnotation::GPUBlock) {
                    *outer_anchor = sl.var;
                    break;
                }
            }
            return !outer_anchor->empty();
        }
        int par_pos = -1;
        for (int k = static_cast<int>(sim.inner_to_outer.size()) - 1; k >= 0; --k) {
            if (sim.inner_to_outer[k].annotation == LoopAnnotation::Parallel) {
                par_pos = k;
                *outer_anchor = sim.inner_to_outer[k].var;
                break;
            }
        }
        if (par_pos < 0) {
            *outer_anchor = sim.inner_to_outer.back().var;
            par_pos = static_cast<int>(sim.inner_to_outer.size()) - 1;
        }
        for (int k = par_pos - 1; k >= 0; --k) {
            if (!sim.inner_to_outer[k].is_rvar &&
                sim.inner_to_outer[k].annotation == LoopAnnotation::Serial) {
                *inner_anchor = sim.inner_to_outer[k].var;
                break;
            }
        }
        return !outer_anchor->empty();
    };

    // Rank root intermediate producers by allocated bytes descending so high-traffic DRAM /
    // GPU-launch boundaries are merged first.
    std::vector<std::pair<int, int64_t>> root_prods;
    for (const FuncNode &node : dag.nodes) {
        if (node.is_output || is_extern_func(node)) {
            continue;
        }
        const FuncScheduleSpec *ps = base_tree.find_func(node.name);
        if (!ps || ps->placement != PlacementKind::ComputeRoot ||
            ps->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        bool seq_rec = false;
        for (const StageAnalysis &sa : node.stages) {
            if (sa.has_sequential_self_dep && sa.pure_dims.empty()) {
                seq_rec = true;
                break;
            }
        }
        if (seq_rec) {
            continue;
        }
        root_prods.emplace_back(node.topo_index,
                                intermediate_sink_bytes(dag, base_tree, node.topo_index));
    }
    std::stable_sort(root_prods.begin(), root_prods.end(),
                     [](const auto &a, const auto &b) { return a.second > b.second; });

    // 1. Pairwise producer->consumer group merges (`Inline`, tile `ComputeAt` / `GPUShared`,
    //    and CPU monotonic `StoreAtComputeAt` sliding windows).
    int merge_prods_tried = 0;
    for (const auto &[p_idx, _] : root_prods) {
        if (merge_prods_tried >= 8) {
            break;
        }
        const FuncNode &pnode = dag.nodes[p_idx];
        const bool unanchored = nothing_anchored_to(base_tree, pnode.name);

        if (unanchored && can_inline_func(pnode) &&
            total_node_alu_ops(pnode) <= tuning.grammar.max_inlined_ast_ops * 2) {
            ScheduleTree inl = base_tree;
            if (FuncScheduleSpec *ps = inl.find_func(pnode.name)) {
                ps->placement = PlacementKind::ComputeInline;
                ps->stages.clear();
                emit_cand(std::move(inl));
            }
        }

        const auto sites = collect_effective_read_sites(dag, base_tree, p_idx);
        int single_host = -1;
        bool multi_hosts = false;
        for (const auto &[c_idx, _st] : sites) {
            if (c_idx < 0 || c_idx >= static_cast<int>(sink.size()) || sink[c_idx] < 0) {
                multi_hosts = true;
                break;
            }
            const int h = sink[c_idx];
            if (single_host < 0) {
                single_host = h;
            } else if (single_host != h) {
                multi_hosts = true;
                break;
            }
        }
        if (multi_hosts || single_host < 0 || single_host == p_idx || !unanchored) {
            continue;
        }
        bool has_scatter = false;
        for (const StageAnalysis &sa : pnode.stages) {
            if (sa.has_scatter_store) {
                has_scatter = true;
                break;
            }
        }
        if (has_scatter) {
            continue;
        }

        const FuncNode &hnode = dag.nodes[single_host];
        std::string outer_var;
        std::string inner_var;
        if (!find_host_anchors(hnode, &outer_var, &inner_var)) {
            continue;
        }
        ++merge_prods_tried;

        if (is_gpu) {
            std::vector<int64_t> cbox(hnode.root_bounds.size(), 1);
            if (!cbox.empty()) {
                cbox[0] = (std::min)(int64_t{32}, hnode.root_bounds[0].extent_est);
            }
            if (cbox.size() >= 2) {
                cbox[1] = (std::min)(int64_t{8}, hnode.root_bounds[1].extent_est);
            }
            const std::vector<int64_t> pbox =
                compute_exact_producer_box_extents(dag, pnode, hnode, cbox);
            const uint64_t sh_bytes = compute_box_bytes(pnode, pbox);
            const uint64_t sh_cap =
                hw.gpu.threadgroup_memory_bytes > 0 ? hw.gpu.threadgroup_memory_bytes : 32768ULL;
            if (sh_bytes > 0 && sh_bytes <= sh_cap / 2) {
                ScheduleTree sh_cand = base_tree;
                if (FuncScheduleSpec *ps = sh_cand.find_func(pnode.name)) {
                    ps->placement = PlacementKind::ComputeAt;
                    ps->compute_at_func = hnode.name;
                    ps->compute_at_var = outer_var;
                    ps->memory_type = MemoryType::GPUShared;
                    GPUCandidateConfig gcfg;
                    gcfg.bx = 32;
                    gcfg.by = 8;
                    apply_canonical_tiling(
                        *ps, pnode, trace, target, hw, CPUCandidateConfig{}, gcfg, tuning.grammar, &pbox);
                    apply_rdom_decomposition(
                        *ps, pnode, trace, target, hw, CPUCandidateConfig{}, gcfg, tuning.grammar, &pbox);
                    emit_cand(std::move(sh_cand));
                }
            }
        } else {
            {
                ScheduleTree tile_cand = base_tree;
                if (FuncScheduleSpec *ps = tile_cand.find_func(pnode.name)) {
                    ps->placement = PlacementKind::ComputeAt;
                    ps->compute_at_func = hnode.name;
                    ps->compute_at_var = !inner_var.empty() ? inner_var : outer_var;
                    ps->hoist_storage = !inner_var.empty();
                    ps->memory_type = MemoryType::Auto;
                    CPUCandidateConfig ccfg;
                    ccfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
                    apply_canonical_tiling(
                        *ps, pnode, trace, target, hw, ccfg, GPUCandidateConfig{}, tuning.grammar);
                    apply_rdom_decomposition(
                        *ps, pnode, trace, target, hw, ccfg, GPUCandidateConfig{}, tuning.grammar);
                    emit_cand(std::move(tile_cand));
                }
            }
            const int64_t span_y = max_outgoing_stencil_span(dag, pnode, 1);
            if (!inner_var.empty() && pnode.root_bounds.size() >= 2 && span_y >= 2 && span_y <= 16) {
                int fold_f = 2;
                while (fold_f < span_y + 1 && fold_f < 32) {
                    fold_f *= 2;
                }
                ScheduleTree slide_cand = base_tree;
                if (FuncScheduleSpec *ps = slide_cand.find_func(pnode.name)) {
                    ps->placement = PlacementKind::StoreAtComputeAt;
                    ps->store_at_func = hnode.name;
                    ps->store_at_var = outer_var;
                    ps->compute_at_func = hnode.name;
                    ps->compute_at_var = inner_var;
                    ps->hoist_storage = true;
                    ps->fold_storage = StorageFoldSpec{pnode.root_bounds[1].var, fold_f, true};
                    CPUCandidateConfig ccfg;
                    ccfg.lattice_level = DominanceLatticeLevel::SlidingRing;
                    apply_canonical_tiling(
                        *ps, pnode, trace, target, hw, ccfg, GPUCandidateConfig{}, tuning.grammar);
                    apply_rdom_decomposition(
                        *ps, pnode, trace, target, hw, ccfg, GPUCandidateConfig{}, tuning.grammar);
                    emit_cand(std::move(slide_cand));
                }
            }
        }
    }

    // 2. Per-edge data-dependent gather `SplitCone` (`clone_in`) moves (`local_laplacian` pyramids).
    const PipelineWork pwork = compute_pipeline_work(dag);
    std::set<std::pair<std::string, std::string>> sparse_gather_edges;
    for (const GatherWork &gw : pwork.gathers) {
        if (gw.points_if_recomputed < gw.points_at_root) {
            sparse_gather_edges.emplace(gw.producer, gw.consumer);
        }
    }
    for (const FuncNode &pnode : dag.nodes) {
        if (pnode.is_output || is_extern_func(pnode) || num_func_stages(pnode) != 1) {
            continue;
        }
        const FuncScheduleSpec *orig_ps = base_tree.find_func(pnode.name);
        if (!orig_ps || orig_ps->placement != PlacementKind::ComputeRoot ||
            orig_ps->has_lock(ScheduleLock::Placement)) {
            continue;
        }
        const bool already_split = std::any_of(
            orig_ps->virtual_nodes.begin(), orig_ps->virtual_nodes.end(),
            [](const VirtualStageSpec &vn) { return vn.kind == VirtualNodeKind::SplitCone; });
        if (already_split) {
            continue;
        }

        std::vector<const FuncNode *> gather_direct_consumers;
        for (const std::string &cname : pnode.consumers) {
            const FuncNode *cn = dag.find_node(cname);
            if (!cn) {
                continue;
            }
            bool edge_gathers = sparse_gather_edges.count({pnode.name, cn->name}) > 0;
            for (const EdgeFootprint &ef : cn->incoming_edges) {
                if (ef.producer_name != pnode.name) {
                    continue;
                }
                if (ef.has_data_dependent_gather) {
                    edge_gathers = true;
                    break;
                }
                for (size_t d = 0; d < ef.data_dependent_dims.size() && d < pnode.root_bounds.size(); ++d) {
                    if (ef.data_dependent_dims[d] &&
                        ef.distinct_index_exprs_per_dim[d] > 0 &&
                        ef.distinct_index_exprs_per_dim[d] < pnode.root_bounds[d].extent_est) {
                        edge_gathers = true;
                        break;
                    }
                }
                if (edge_gathers) {
                    break;
                }
            }
            if (edge_gathers) {
                gather_direct_consumers.push_back(cn);
            }
        }
        if (gather_direct_consumers.empty()) {
            continue;
        }
        if (gather_direct_consumers.size() == pnode.consumers.size() &&
            can_inline_func(pnode) && nothing_anchored_to(base_tree, pnode.name)) {
            ScheduleTree inl_g = base_tree;
            if (FuncScheduleSpec *ps = inl_g.find_func(pnode.name)) {
                ps->placement = PlacementKind::ComputeInline;
                ps->stages.clear();
                emit_cand(std::move(inl_g));
            }
            continue;
        }
        if (pnode.consumers.size() >= 2) {
            ScheduleTree clone_cand = base_tree;
            FuncScheduleSpec *ps = clone_cand.find_func(pnode.name);
            bool added_clone = false;
            for (const FuncNode *gcons : gather_direct_consumers) {
                const int h_idx =
                    (gcons->topo_index >= 0 && gcons->topo_index < static_cast<int>(sink.size())) ?
                        sink[gcons->topo_index] :
                        -1;
                if (h_idx < 0 || h_idx == pnode.topo_index) {
                    continue;
                }
                const FuncNode &hnode = dag.nodes[h_idx];
                std::string outer_var;
                std::string inner_var;
                if (!find_host_anchors(hnode, &outer_var, &inner_var)) {
                    continue;
                }
                VirtualStageSpec ci;
                ci.kind = VirtualNodeKind::SplitCone;
                ci.consumer_funcs.push_back(gcons->name);
                ci.anchor_func = hnode.name;
                if (!is_gpu && !inner_var.empty()) {
                    ci.store_at_var = outer_var;
                    ci.compute_at_var = inner_var;
                    ci.hoist_storage = true;
                } else {
                    ci.compute_at_var = outer_var;
                    ci.hoist_storage = !is_gpu;
                }
                ci.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
                ci.vec_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, target, hw);
                ci.bx = 16;
                ci.by = 8;
                ps->virtual_nodes.push_back(std::move(ci));
                added_clone = true;
            }
            if (added_clone) {
                emit_cand(std::move(clone_cand));
            }
        }
    }

    // 3. 4D `(x, y, z, c)` slice-dimension pyramid hoisting (`lens_blur` cost-volume pyramids).
    if (!is_gpu && dag.max_pyramid_depth >= 2) {
        const uint64_t llc_cap =
            hw.cache_hierarchy.slc_or_l3_bytes > 0 ?
                hw.cache_hierarchy.slc_or_l3_bytes :
                hw.cache_hierarchy.l2_bytes_per_core * 2;
        for (const FuncNode &snode : dag.nodes) {
            if (is_extern_func(snode) || snode.root_bounds.size() < 4 || snode.stages.size() != 1) {
                continue;
            }
            const FuncScheduleSpec *ss = base_tree.find_func(snode.name);
            if (!ss || ss->placement != PlacementKind::ComputeRoot ||
                ss->has_lock(ScheduleLock::Stages)) {
                continue;
            }
            const int64_t z_ext = snode.root_bounds[2].extent_est;
            const int64_t c_ext = snode.root_bounds[3].extent_est;
            if (z_ext * c_ext < 4) {
                continue;
            }

            // Collect upstream 4D pyramid stages with identical `(z, c)` extents whose consumers
            // stay strictly inside `snode`'s cone.
            std::set<int> cone{snode.topo_index};
            std::vector<int> hoist_members;
            for (int i = snode.topo_index - 1; i >= 0; --i) {
                const FuncNode &un = dag.nodes[i];
                if (un.is_output || is_extern_func(un) || un.root_bounds.size() != snode.root_bounds.size() ||
                    un.root_bounds[2].extent_est != z_ext || un.root_bounds[3].extent_est != c_ext ||
                    un.consumers.empty()) {
                    continue;
                }
                const bool all_in_cone = std::all_of(
                    un.consumers.begin(), un.consumers.end(), [&](const std::string &cn) {
                        const FuncNode *cnode = dag.find_node(cn);
                        return cnode != nullptr && cone.count(cnode->topo_index) > 0;
                    });
                if (!all_in_cone) {
                    continue;
                }
                const uint64_t slice_2d_bytes = static_cast<uint64_t>(
                    (std::max)(int64_t{1}, un.estimated_root_bytes) / (std::max)(int64_t{1}, z_ext * c_ext));
                if (slice_2d_bytes > llc_cap / 2) {
                    continue;
                }
                cone.insert(i);
                const FuncScheduleSpec *us = base_tree.find_func(un.name);
                if (us && us->placement == PlacementKind::ComputeRoot &&
                    !us->has_lock(ScheduleLock::Placement) &&
                    nothing_anchored_to(base_tree, un.name)) {
                    hoist_members.push_back(i);
                }
            }
            if (hoist_members.empty()) {
                continue;
            }

            ScheduleTree zc_cand = base_tree;
            FuncScheduleSpec *dst_s = zc_cand.find_func(snode.name);
            if (!dst_s) {
                continue;
            }
            StageScheduleSpec st0;
            st0.stage_index = 0;
            const int vlanes = natural_vector_lanes(snode, target, hw);
            if (vlanes >= 2 && snode.root_bounds[0].extent_est >= vlanes) {
                st0.splits.push_back(
                    {snode.root_bounds[0].var, "pg_zc_xo", "pg_zc_xi", vlanes, TailStrategy::GuardWithIf, false});
                st0.bindings.push_back({"pg_zc_xi", LoopAnnotation::Vectorize, false});
                st0.reorder_vars = {"pg_zc_xi", "pg_zc_xo", snode.root_bounds[1].var,
                                    snode.root_bounds[2].var, snode.root_bounds[3].var};
            } else {
                st0.reorder_vars = {snode.root_bounds[0].var, snode.root_bounds[1].var,
                                    snode.root_bounds[2].var, snode.root_bounds[3].var};
            }
            for (size_t d = 4; d < snode.root_bounds.size(); ++d) {
                st0.reorder_vars.push_back(snode.root_bounds[d].var);
            }
            st0.fuses.push_back({snode.root_bounds[2].var, snode.root_bounds[3].var, "pg_zc_par"});
            st0.bindings.push_back({"pg_zc_par", LoopAnnotation::Parallel, false});
            dst_s->stages = {std::move(st0)};

            for (int u_idx : hoist_members) {
                const FuncNode &un = dag.nodes[u_idx];
                FuncScheduleSpec *us = zc_cand.find_func(un.name);
                if (!us) {
                    continue;
                }
                us->placement = PlacementKind::ComputeAt;
                us->compute_at_func = snode.name;
                us->compute_at_var = "pg_zc_par";
                us->hoist_storage = true;
                us->memory_type = MemoryType::Auto;
                CPUCandidateConfig ccfg;
                ccfg.lattice_level = DominanceLatticeLevel::OuterTileComputeAt;
                apply_canonical_tiling(
                    *us, un, trace, target, hw, ccfg, GPUCandidateConfig{}, tuning.grammar);
                apply_rdom_decomposition(
                    *us, un, trace, target, hw, ccfg, GPUCandidateConfig{}, tuning.grammar);
            }
            emit_cand(std::move(zc_cand));
        }
    }

    return out;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
