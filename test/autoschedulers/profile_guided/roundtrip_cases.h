#ifndef PGAS_ROUNDTRIP_CASES_H
#define PGAS_ROUNDTRIP_CASES_H

// Collects ScheduleTrees that exercise distinct emitter paths (virtual nodes, rfactor, GPU
// bindings, target directives, ...) for the emitted-schedule round-trip test. Both the emitter
// and the checker recompute the cases with this code, so it must stay deterministic.

#include "Analyzer.h"
#include "Candidates.h"
#include "HardwareModel.h"
#include "HardwareProfile.h"
#include "Options.h"
#include "Pruner.h"
#include "ScheduleTree.h"
#include "SearchPipeline.h"
#include "Tactics.h"
#include "TraceAnalyzer.h"
#include "TuningConfig.h"

#include "golden_fixtures.h"

#include <algorithm>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace pgas_roundtrip {

using namespace Halide;
using namespace Halide::Internal::Autoscheduler::ProfileGuided;

struct RoundtripCase {
    std::string name;      // <fixture>__<target tag>__<first feature>
    std::string features;  // Every feature label this tree was selected for
    ScheduleTree tree;
};

// Targets whose emitter paths differ materially (CPU + SME2, Metal, CUDA, x86 AMX).
inline std::vector<pgas_golden::GoldenTarget> roundtrip_targets() {
    std::vector<pgas_golden::GoldenTarget> out;
    for (const auto &t : pgas_golden::all_targets()) {
        if (t.tag != "x86_64_linux_avx2") {
            out.push_back(t);
        }
    }
    return out;
}

inline HardwareProfile load_roundtrip_hardware(const pgas_golden::GoldenTarget &gt, const std::string &source_dir,
                                               const std::string &golden_dir) {
    const std::filesystem::path path = gt.in_targets_dir ?
                                           std::filesystem::path(source_dir) / "targets" / gt.hw_profile :
                                           std::filesystem::path(golden_dir) / "hw" / gt.hw_profile;
    return HardwareProfile::load_from_json_file(path.string());
}

// Feature predicates, in the order cases are reported. Each picks the first matching tree.
struct Feature {
    const char *label;
    bool (*has)(const ScheduleTree &, const Target &);
};

template<typename Pred>
bool any_func(const ScheduleTree &t, Pred p) {
    return std::any_of(t.funcs.begin(), t.funcs.end(), p);
}

template<typename Pred>
bool any_stage(const ScheduleTree &t, Pred p) {
    return any_func(t, [&](const FuncScheduleSpec &f) { return std::any_of(f.stages.begin(), f.stages.end(), p); });
}

inline bool has_virtual(const ScheduleTree &t, VirtualNodeKind k) {
    return any_func(t, [&](const FuncScheduleSpec &f) {
        return std::any_of(f.virtual_nodes.begin(), f.virtual_nodes.end(),
                           [&](const VirtualStageSpec &v) { return v.kind == k; });
    });
}

inline bool has_directive(const ScheduleTree &t, TargetDirectiveKind k) {
    auto match = [&](const std::vector<TargetDirective> &v) {
        return std::any_of(v.begin(), v.end(), [&](const TargetDirective &d) { return d.kind == k; });
    };
    return any_func(t, [&](const FuncScheduleSpec &f) {
        return match(f.target_directives) ||
               std::any_of(f.stages.begin(), f.stages.end(),
                           [&](const StageScheduleSpec &s) { return match(s.target_directives); });
    });
}

inline const std::vector<Feature> &features() {
    static const std::vector<Feature> f = {
        {"self_wrap_root", [](const ScheduleTree &t, const Target &) { return has_virtual(t, VirtualNodeKind::SelfWrapRoot); }},
        {"wrap_edge", [](const ScheduleTree &t, const Target &) { return has_virtual(t, VirtualNodeKind::WrapEdge); }},
        {"split_cone", [](const ScheduleTree &t, const Target &) { return has_virtual(t, VirtualNodeKind::SplitCone); }},
        {"factor_reduction", [](const ScheduleTree &t, const Target &) { return has_virtual(t, VirtualNodeKind::FactorReduction); }},
        {"rfactor", [](const ScheduleTree &t, const Target &) { return any_stage(t, [](const StageScheduleSpec &s) { return s.rfactor.enabled; }); }},
        {"atomic", [](const ScheduleTree &t, const Target &) { return any_stage(t, [](const StageScheduleSpec &s) { return s.use_atomic; }); }},
        {"tile_memory", [](const ScheduleTree &t, const Target &) { return any_func(t, [](const FuncScheduleSpec &f) { return f.memory_type == MemoryType::Tile; }); }},
        {"sme_streaming", [](const ScheduleTree &t, const Target &) { return any_stage(t, [](const StageScheduleSpec &s) { return !s.sme_streaming_var.empty(); }); }},
        {"vnni_split_storage", [](const ScheduleTree &t, const Target &) { return has_directive(t, TargetDirectiveKind::VNNISplitStorage); }},
        {"gpu_max_registers", [](const ScheduleTree &t, const Target &) { return any_func(t, [](const FuncScheduleSpec &f) { return f.gpu_max_registers > 0; }); }},
        {"gpu_shared", [](const ScheduleTree &t, const Target &) { return any_func(t, [](const FuncScheduleSpec &f) { return f.memory_type == MemoryType::GPUShared; }); }},
        {"gpu_lanes", [](const ScheduleTree &t, const Target &) { return any_stage(t, [](const StageScheduleSpec &s) { return std::any_of(s.bindings.begin(), s.bindings.end(), [](const LoopBinding &b) { return b.annotation == LoopAnnotation::GPULane; }); }); }},
        {"fold_storage", [](const ScheduleTree &t, const Target &) { return any_func(t, [](const FuncScheduleSpec &f) { return f.fold_storage.has_value(); }); }},
        {"bound_extents", [](const ScheduleTree &t, const Target &) { return any_func(t, [](const FuncScheduleSpec &f) { return !f.bound_extents.empty(); }); }},
        {"compute_with", [](const ScheduleTree &t, const Target &) { return any_func(t, [](const FuncScheduleSpec &f) { return !f.compute_with_func.empty(); }); }},
        {"hoist_storage", [](const ScheduleTree &t, const Target &) { return any_func(t, [](const FuncScheduleSpec &f) { return f.hoist_storage; }); }},
        {"async", [](const ScheduleTree &t, const Target &) { return any_func(t, [](const FuncScheduleSpec &f) { return f.async_producer; }); }},
        {"prefetch", [](const ScheduleTree &t, const Target &) { return any_stage(t, [](const StageScheduleSpec &s) { return !s.prefetches.empty(); }); }},
        {"param_guards", [](const ScheduleTree &t, const Target &) { return any_func(t, [](const FuncScheduleSpec &f) { return !f.param_guards.empty() || !f.specializations.empty(); }); }},
    };
    return f;
}

// Every tree in the pool is a candidate the plugin may emit: the baseline, the analytical seed,
// the cross-target roofline winner, each subgraph's ranked pool (grafted onto the baseline), and
// the legalized default-registry tactic moves.
inline std::vector<RoundtripCase> collect_cases(const pgas_golden::Fixture &fx, const Pipeline &pipeline,
                                                const pgas_golden::GoldenTarget &gt, const HardwareProfile &hw,
                                                const FuncGraphInfo &dag) {
    const Target target(gt.target);
    const TuningConfig tuning;
    const Options options;
    const TraceReport trace;

    std::vector<std::pair<std::string, ScheduleTree>> pool;
    const ScheduleTree baseline = generate_baseline_schedule(dag, target, hw, tuning);
    pool.emplace_back("baseline", baseline);

    const HardwareModel hm = HardwareModel::from_profile(target, hw, tuning);
    BudgetTimer timer(1e9);
    SearchSession session{pipeline, dag, nullptr, target, hm, options, timer};
    SearchPipeline seed_pipeline;
    seed_pipeline.add_stage(make_analytical_seed_stage());
    seed_pipeline.execute(session);
    pool.emplace_back("analytical_seed", session.best_tree);

    const int num_subgraphs = dag.subgraphs.empty() ? 1 : static_cast<int>(dag.subgraphs.size());
    const int raw_limit = std::max(options.num_candidates * 4, 64);
    std::vector<std::vector<ScheduleTree>> ranked_pools;
    for (int s = 0; s < num_subgraphs; ++s) {
        const uint64_t sg_seed = options.seed ^ (static_cast<uint64_t>(s + 1) * 0x9e3779b97f4a7c15ULL);
        const int sg_nodes = s < static_cast<int>(dag.subgraphs.size()) ?
                                 static_cast<int>(dag.subgraphs[s].func_indices.size()) :
                                 8;
        const int sg_raw_limit = (num_subgraphs >= 8 && sg_nodes <= 4) ? std::min(raw_limit, 24) : raw_limit;
        std::vector<ScheduleTree> ranked = filter_and_rank_candidates(
            enumerate_subgraph_candidates(dag, trace, s, target, hw, sg_raw_limit, sg_seed, tuning, nullptr, &baseline),
            dag, trace, s, target, hw, options.num_candidates, options.memory_limit_bytes, tuning);
        if (ranked.empty()) {
            ranked.push_back(baseline);
        }
        ranked_pools.push_back(std::move(ranked));
    }
    auto graft = [&](const std::vector<ScheduleTree> &per_sg) {
        return dag.subgraphs.empty() ? per_sg[0] : graft_subgraph_schedules(dag, per_sg);
    };
    std::vector<ScheduleTree> rank0;
    for (const auto &p : ranked_pools) {
        rank0.push_back(p[0]);
    }
    pool.emplace_back("roofline_winner", graft(rank0));
    for (int s = 0; s < num_subgraphs; ++s) {
        for (size_t i = 1; i < ranked_pools[s].size(); ++i) {
            std::vector<ScheduleTree> per_sg = rank0;
            per_sg[s] = ranked_pools[s][i];
            pool.emplace_back("pool", graft(per_sg));
        }
    }
    TacticalContext ctx{dag, nullptr, target, hm, tuning};
    ctx.baseline_tree = &baseline;
    for (ScheduleMove &m : TacticRegistry::default_registry().propose_moves(ctx, session.best_tree)) {
        pool.emplace_back("move", std::move(m.candidate));
    }

    std::vector<RoundtripCase> cases;
    std::set<uint64_t> seen;
    auto add = [&](const std::string &label, const ScheduleTree &t) {
        if (seen.insert(t.structural_hash()).second) {
            cases.push_back({fx.name + "__" + gt.tag + "__" + label, label, t});
            return;
        }
        for (RoundtripCase &c : cases) {
            if (c.tree.structural_hash() == t.structural_hash()) {
                c.features += "," + label;
            }
        }
    };
    add("roofline_winner", pool[2].second);
    add("analytical_seed", pool[1].second);
    for (const Feature &f : features()) {
        for (const auto &[origin, tree] : pool) {
            if (f.has(tree, target)) {
                add(f.label, tree);
                break;
            }
        }
    }
    return cases;
}

}  // namespace pgas_roundtrip

#endif  // PGAS_ROUNDTRIP_CASES_H
