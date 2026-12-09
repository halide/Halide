#include "SearchPipeline.h"

#include "ASLog.h"
#include "Candidates.h"
#include "GuardSynthesizer.h"
#include "IsoSearch.h"
#include "Legality.h"
#include "Pruner.h"
#include "RecomputeOrStore.h"
#include "SandboxedRunner.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

struct Fnv64 {
    uint64_t h = 14695981039346656037ULL;

    void mix_u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            h ^= (v & 0xffULL);
            h *= 1099511628211ULL;
            v >>= 8;
        }
    }

    void mix_i64(int64_t v) {
        mix_u64(static_cast<uint64_t>(v));
    }

    void mix_str(const std::string &s) {
        mix_u64(static_cast<uint64_t>(s.size()));
        for (unsigned char c : s) {
            h ^= c;
            h *= 1099511628211ULL;
        }
    }
};

uint64_t single_func_spec_hash(const FuncScheduleSpec &fs) {
    ScheduleTree one;
    one.funcs.push_back(fs);
    return one.structural_hash();
}

}  // namespace

uint64_t compute_fusion_group_hash(const FuncGraphInfo &dag,
                                   const ScheduleTree &tree,
                                   const Subgraph &group) {
    Fnv64 hasher;
    std::unordered_set<std::string> group_names;
    hasher.mix_u64(static_cast<uint64_t>(group.func_indices.size()));
    for (int f_idx : group.func_indices) {
        hasher.mix_i64(f_idx);
        if (f_idx >= 0 && static_cast<size_t>(f_idx) < dag.nodes.size()) {
            group_names.insert(dag.nodes[static_cast<size_t>(f_idx)].name);
        }
        if (f_idx >= 0 && static_cast<size_t>(f_idx) < tree.funcs.size()) {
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
        if (ext_idx < 0 || static_cast<size_t>(ext_idx) >= tree.funcs.size()) {
            continue;
        }
        for (const VirtualStageSpec &vn : tree.funcs[static_cast<size_t>(ext_idx)].virtual_nodes) {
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

    return hasher.h;
}

// -----------------------------------------------------------------------------
// AnalyticalCostEvaluator & SurrogateCostEvaluator
// -----------------------------------------------------------------------------

AnalyticalCostEvaluator::AnalyticalCostEvaluator(const FuncGraphInfo &dag,
                                                 const TraceReport *trace,
                                                 const HardwareModel &hw_model)
    : dag_(dag), trace_(trace), hw_model_(hw_model) {
}

CostEvaluation AnalyticalCostEvaluator::evaluate(const ScheduleTree &candidate, double /*budget_sec*/) {
    const ScheduleDiagnosis diag = analyze_schedule_state(dag_, trace_, candidate, hw_model_);
    CostEvaluation res;
    res.succeeded = diag.legal && diag.capacities_feasible;
    res.estimated_ns = diag.total_objective_ns;
    res.exact_wall_clock = false;
    return res;
}

SurrogateCostEvaluator::SurrogateCostEvaluator(const FuncGraphInfo &dag,
                                               const HardwareProfile &hw,
                                               const SurrogateModel &surrogate)
    : dag_(dag),
      trace_(nullptr),
      owned_hw_model_(HardwareModel::from_profile(get_host_target(), hw)),
      hw_model_(owned_hw_model_),
      surrogate_(surrogate) {
}

SurrogateCostEvaluator::SurrogateCostEvaluator(const FuncGraphInfo &dag,
                                               const TraceReport *trace,
                                               const HardwareModel &hw_model,
                                               const SurrogateModel &surrogate)
    : dag_(dag), trace_(trace), owned_hw_model_(), hw_model_(hw_model), surrogate_(surrogate) {
}

CostEvaluation SurrogateCostEvaluator::evaluate(const ScheduleTree &candidate, double /*budget_sec*/) {
    const ScheduleDiagnosis diag = analyze_schedule_state(dag_, trace_, candidate, hw_model_);
    CostEvaluation res;
    res.succeeded = diag.legal && diag.capacities_feasible;
    double sum_ns = 0.0;
    const size_t n = std::min(dag_.nodes.size(), candidate.funcs.size());
    for (size_t i = 0; i < n; ++i) {
        const FuncNode &node = dag_.nodes[i];
        const FuncScheduleSpec &spec = candidate.funcs[i];
        if (node.is_extern || (node.is_wrapper && node.producers.empty()) ||
            (spec.placement == PlacementKind::ComputeInline && !node.is_output)) {
            continue;
        }
        const EvaluatedFuncState *eval_st = i < diag.funcs.size() ? &diag.funcs[i] : nullptr;
        const auto feats =
            SurrogateModel::extract_features(spec, node, nullptr, hw_model_.raw_profile, eval_st);
        sum_ns += surrogate_.predict_func_candidate_score_ns(node.name, spec, feats);
    }
    res.estimated_ns = sum_ns;
    res.exact_wall_clock = false;
    return res;
}

// -----------------------------------------------------------------------------
// MemoizedGroupEvaluator
// -----------------------------------------------------------------------------

MemoizedGroupEvaluator::MemoizedGroupEvaluator(const Pipeline &pipeline,
                                               const FuncGraphInfo &dag,
                                               const Target &target,
                                               const HardwareModel &hw_model,
                                               const Options &options)
    : pipeline_(pipeline), dag_(dag), target_(target), hw_model_(hw_model), group_options_(options) {
    group_options_.tuning.search.timing_min_sec =
        std::min(0.03, options.tuning.search.timing_min_sec);
    group_options_.tuning.search.gpu_timing_min_sec =
        std::min(0.08, options.tuning.search.gpu_timing_min_sec);
}

CostEvaluation MemoizedGroupEvaluator::evaluate(const ScheduleTree &candidate, double budget_sec) {
    BudgetTimer local_timer(std::max(0.5, budget_sec));
    int dummy_evals = 0;
    auto batch_res = evaluate_batch({candidate}, local_timer, /*reserve_sec=*/0.0, dummy_evals, nullptr);
    return batch_res.empty() ? CostEvaluation{} : batch_res.front();
}

std::vector<CostEvaluation> MemoizedGroupEvaluator::evaluate_batch(
    const std::vector<ScheduleTree> &candidates,
    BudgetTimer &timer,
    double reserve_sec,
    int &total_evals,
    DecisionLog * /*dlog*/) {
    std::vector<CostEvaluation> results(candidates.size());
    if (candidates.empty()) {
        return results;
    }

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
                    results[ci] = {true, hit->second.wall_ns + gpu_launch_ns, true};
                }
                continue;
            }
            ++cache_misses_;
            const double rem = std::max(0.5, timer.remaining_sec() - reserve_sec);
            const std::vector<CandidateRunResult> r = evaluate_candidates_batch(
                pipeline_, {cand}, dag_, target_, hw_model_.raw_profile, group_options_,
                /*collect_profile_counters=*/false, rem);
            ++total_evals;
            const bool ok = !r.empty() && r[0].succeeded && r[0].wall_time_ns > 0.0 &&
                            std::isfinite(r[0].wall_time_ns);
            CachedGroupEntry entry;
            entry.succeeded = ok;
            entry.wall_ns = ok ? r[0].wall_time_ns : 0.0;
            entry.compile_sec = !r.empty() ? r[0].compile_sec : 0.0;
            cache_[gh] = entry;
            if (ok) {
                results[ci] = {true, entry.wall_ns, true};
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
            const double rem = std::max(0.8, timer.remaining_sec() - reserve_sec);
            const std::vector<CandidateRunResult> r = evaluate_candidates_batch(
                pipeline_, {cand}, dag_, target_, hw_model_.raw_profile, group_options_,
                /*collect_profile_counters=*/false, rem);
            ++total_evals;
            if (!r.empty() && r[0].succeeded && r[0].wall_time_ns > 0.0 &&
                std::isfinite(r[0].wall_time_ns)) {
                results[ci] = {true, r[0].wall_time_ns, true};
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
                const double rem = std::max(0.6, timer.remaining_sec() - reserve_sec);
                const std::vector<CandidateRunResult> gr = evaluate_candidates_batch(
                    pipeline_, {cand}, gdag, target_, hw_model_.raw_profile, group_options_,
                    /*collect_profile_counters=*/false, rem,
                    /*isolated_subgraph_id=*/static_cast<int>(gi),
                    /*enforce_batch_hard_cap=*/true);
                ++total_evals;
                CachedGroupEntry entry;
                entry.intermediate_bytes = interm_bytes;
                if (!gr.empty() && gr[0].succeeded && gr[0].wall_time_ns > 0.0 &&
                    std::isfinite(gr[0].wall_time_ns)) {
                    entry.succeeded = true;
                    entry.wall_ns = gr[0].wall_time_ns;
                    entry.compile_sec = gr[0].compile_sec;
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
            results[ci] = {true, std::max(1.0, predicted_ns - gpu_launch_ns), false};
        }
    }

    return results;
}

// -----------------------------------------------------------------------------
// SearchPipeline & Reusable SearchStages
// -----------------------------------------------------------------------------

namespace {

class AnalyticalSeedStage final : public SearchStage {
public:
    explicit AnalyticalSeedStage(const ScheduleTree *locked_seed)
        : locked_seed_(locked_seed) {
    }

    std::string_view name() const override {
        return "AnalyticalSeed";
    }

    void run(SearchSession &session) override {
        ScheduleTree seed = generate_baseline_schedule(
            session.dag, session.target, session.hw_model.raw_profile,
            session.options.tuning, locked_seed_);
        inline_cheaper_to_recompute(seed, session.dag);
        apply_hardware_binding_and_legality(
            seed, session.dag, session.trace, session.target,
            session.hw_model.raw_profile, session.options.tuning.grammar);
        AnalyticalCostEvaluator eval(session.dag, session.trace, session.hw_model);
        const CostEvaluation c = eval.evaluate(seed, 0.1);
        session.best_tree = std::move(seed);
        session.best_score_ns = c.succeeded ? c.estimated_ns : std::numeric_limits<double>::infinity();
    }

private:
    const ScheduleTree *locked_seed_ = nullptr;
};

class TacticalGroupBeamStage final : public SearchStage {
public:
    TacticalGroupBeamStage(const TacticRegistry *registry, int max_rounds, int max_moves)
        : registry_(registry != nullptr ? registry : &TacticRegistry::default_registry()),
          max_rounds_(std::max(1, max_rounds)),
          max_moves_(std::max(1, max_moves)) {
    }

    std::string_view name() const override {
        return "TacticalGroupBeam";
    }

    void run(SearchSession &session) override {
        MemoizedGroupEvaluator group_eval(
            session.pipeline, session.dag, session.target, session.hw_model, session.options);
        std::unordered_set<uint64_t> seen{session.best_tree.structural_hash()};

        // Seed the group cache with `session.best_tree`.
        auto init_eval = group_eval.evaluate_batch(
            {session.best_tree}, session.timer, /*reserve_sec=*/0.5,
            session.total_evaluations, session.decision_log);
        if (!init_eval.empty() && init_eval[0].succeeded) {
            session.best_score_ns = init_eval[0].estimated_ns;
        }

        for (int round = 0; round < max_rounds_ && !session.timer.expired(1.0); ++round) {
            TacticalContext tctx{session.dag, session.trace, session.target,
                                 session.hw_model, session.options.tuning,
                                 session.best_metrics.empty() ? nullptr : &session.best_metrics};
            std::vector<ScheduleTree> all_cands = registry_->propose_candidates(tctx, session.best_tree);
            std::vector<ScheduleTree> batch;
            for (ScheduleTree &c : all_cands) {
                if (static_cast<int>(batch.size()) >= max_moves_) {
                    break;
                }
                if (seen.insert(c.structural_hash()).second) {
                    batch.push_back(std::move(c));
                }
            }
            if (batch.empty()) {
                break;
            }
            const auto scores = group_eval.evaluate_batch(
                batch, session.timer, /*reserve_sec=*/0.5,
                session.total_evaluations, session.decision_log);
            bool improved = false;
            for (size_t i = 0; i < batch.size() && i < scores.size(); ++i) {
                if (scores[i].succeeded && scores[i].estimated_ns < session.best_score_ns) {
                    session.best_score_ns = scores[i].estimated_ns;
                    session.best_tree = batch[i];
                    improved = true;
                }
            }
            if (!improved) {
                break;
            }
        }
    }

private:
    const TacticRegistry *registry_ = nullptr;
    int max_rounds_ = 2;
    int max_moves_ = 10;
};

// -----------------------------------------------------------------------------
// Production Empirical SearchStages (Phase 3G -> Phase 4 CEGAR -> Phase 5)
// -----------------------------------------------------------------------------

ScheduleTree graft_or_single_tree(const FuncGraphInfo &dag,
                                  const std::vector<ScheduleTree> &per_sg) {
    if (per_sg.empty()) {
        return ScheduleTree{};
    }
    if (dag.subgraphs.empty()) {
        return per_sg[0];
    }
    return graft_subgraph_schedules(dag, per_sg);
}

void record_batch_summary(DecisionLog *dlog,
                          const std::string &stage,
                          int requested,
                          double budget_sec,
                          double elapsed_sec,
                          const std::vector<CandidateRunResult> &results) {
    if (dlog == nullptr) {
        return;
    }
    BatchEvalEntry be;
    be.stage = stage;
    be.requested = requested;
    be.budget_sec = budget_sec;
    be.elapsed_sec = elapsed_sec;
    std::vector<double> compile_secs;
    for (const CandidateRunResult &r : results) {
        if (r.compile_sec > 0.0) {
            compile_secs.push_back(r.compile_sec);
        }
        if (r.succeeded) {
            ++be.succeeded;
            if (r.wall_time_ns > 0.0 && std::isfinite(r.wall_time_ns)) {
                const double w_ms = r.wall_time_ns * 1e-6;
                if (be.best_wall_ms < 0.0 || w_ms < be.best_wall_ms) {
                    be.best_wall_ms = w_ms;
                }
            }
        } else if (r.timed_out) {
            ++be.timed_out;
            if (be.first_error.empty() && !r.error_message.empty()) {
                be.first_error = r.error_message;
            }
        } else {
            ++be.failed;
            if (be.first_error.empty() && !r.error_message.empty()) {
                be.first_error = r.error_message;
            }
        }
    }
    if (!compile_secs.empty()) {
        std::nth_element(
            compile_secs.begin(), compile_secs.begin() + compile_secs.size() / 2, compile_secs.end());
        be.median_compile_sec = compile_secs[compile_secs.size() / 2];
    }
    dlog->batches.push_back(std::move(be));
}

double observed_full_compile_sec(const DecisionLog *dlog) {
    if (dlog == nullptr) {
        return 0.0;
    }
    double sec = 0.0;
    for (const BatchEvalEntry &b : dlog->batches) {
        if (b.stage.rfind("groups_iso_sg_", 0) != 0 &&
            b.stage.rfind("phase3b_isolated", 0) != 0) {
            sec = (std::max)(sec, b.median_compile_sec);
        }
    }
    return sec;
}

void record_surrogate_obs(SurrogateModel *surrogate,
                          const ScheduleTree &candidate,
                          const FuncGraphInfo &dag,
                          const CandidateRunResult &res,
                          const HardwareProfile &hw) {
    if (surrogate == nullptr) {
        return;
    }
    for (const FuncNode &node : dag.nodes) {
        const FuncScheduleSpec *spec = candidate.find_func(node.name);
        auto mit = res.func_metrics.find(node.name);
        if (spec != nullptr && mit != res.func_metrics.end() && mit->second.time_ns > 0.0) {
            const double y_ns = mit->second.time_ns + mit->second.device_copy_time_ns;
            const auto coords = SurrogateModel::extract_numeric_coords(*spec);
            surrogate->add_observation(
                SurrogateModel::extract_features(*spec, node, &mit->second, hw),
                y_ns,
                node.name,
                &coords);
        }
    }
}

bool record_whole_pipeline_batch(SearchSession &session,
                                 const std::vector<ScheduleTree> &batch,
                                 const std::vector<CandidateRunResult> &results) {
    bool improved = false;
    const uint64_t base_h = session.baseline_tree.structural_hash();
    for (size_t i = 0; i < batch.size() && i < results.size(); ++i) {
        const CandidateRunResult &r = results[i];
        if (r.timed_out && r.error_message == "Batch budget expired") {
            continue;
        }
        ++session.total_evaluations;
        if (!r.succeeded || r.wall_time_ns <= 0.0 || !std::isfinite(r.wall_time_ns)) {
            continue;
        }
        record_surrogate_obs(
            session.surrogate, batch[i], session.dag, r, session.hw_model.raw_profile);
        session.timed_candidates.push_back(TimedCandidate{batch[i], r.wall_time_ns});
        if (batch[i].structural_hash() == base_h && !std::isfinite(session.baseline_wall_ns)) {
            session.baseline_wall_ns = r.wall_time_ns;
        }
        if (r.wall_time_ns < session.best_score_ns) {
            session.best_score_ns = r.wall_time_ns;
            session.best_tree = batch[i];
            improved = true;
        }
    }
    return improved;
}

double phase4_reserve_sec_for(const Options &options) {
    return (std::min)(options.budget_sec * 0.35, (std::max)(3.5, options.budget_sec * 0.25));
}

// Stage 1: Subgraph screening (`groups_single_screen` + multi-subgraph crossover on compact DAGs,
// or `IsoSearch`-deduplicated isolated subgraph screening + grafted seeds on large DAGs).
class SubgraphGroupScreenStage final : public SearchStage {
public:
    std::string_view name() const override {
        return "SubgraphGroupScreen";
    }

    void run(SearchSession &session) override {
        const HardwareProfile &hw = session.hw_model.raw_profile;
        const bool is_gpu = session.hw_model.caps.is_gpu;
        const int num_subgraphs = static_cast<int>(session.subgraphs.size());
        if (num_subgraphs <= 0 || session.subgraph_pools.empty()) {
            return;
        }

        const double phase4_reserve = phase4_reserve_sec_for(session.options);
        const double t_g0 = session.timer.elapsed_sec();

        auto sg_pts = [&](int s) -> int64_t {
            int64_t pts = 0;
            for (int fidx : session.subgraphs[static_cast<size_t>(s)].func_indices) {
                if (fidx >= 0 && fidx < static_cast<int>(session.dag.nodes.size())) {
                    pts += (std::max)(int64_t{0}, session.dag.nodes[fidx].estimated_root_points);
                }
            }
            return pts;
        };
        std::vector<int> heavy_sgs;
        for (int s = 0; s < num_subgraphs; ++s) {
            if (sg_pts(s) > 8192 && session.subgraph_pools[static_cast<size_t>(s)].size() > 1) {
                heavy_sgs.push_back(s);
            }
        }

        ScheduleTree all_root_recomp = generate_baseline_schedule(
            session.dag, session.target, hw, session.options.tuning, session.seed_ptr);
        inline_cheaper_to_recompute(all_root_recomp, session.dag);
        apply_hardware_binding_and_legality(
            all_root_recomp, session.dag, session.trace, session.target, hw,
            session.options.tuning.grammar);

        const int iso_min_nodes =
            (std::max)(16, session.options.tuning.search.isolated_subgraph_min_func_graph_nodes);
        const bool compact_whole_screen =
            (num_subgraphs <= 1) ||
            (static_cast<int>(session.dag.nodes.size()) < iso_min_nodes) ||
            (heavy_sgs.size() <= 1 && session.dag.nodes.size() <= 35);

        if (compact_whole_screen) {
            std::vector<ScheduleTree> batch;
            auto push_cand = [&](ScheduleTree cand) {
                if (session.evaluated_hashes.insert(cand.structural_hash()).second) {
                    batch.push_back(std::move(cand));
                }
            };
            size_t max_pool = 0;
            for (const auto &p : session.subgraph_pools) {
                max_pool = (std::max)(max_pool, p.size());
            }
            const bool fast_small_dag = (static_cast<int>(session.dag.nodes.size()) < iso_min_nodes);
            const size_t cap =
                (std::min)({static_cast<size_t>((std::max)(4, session.options.num_candidates)),
                            fast_small_dag ? size_t{12} : size_t{8},
                            max_pool});
            for (size_t i = 0; i < cap; ++i) {
                if (num_subgraphs <= 1) {
                    push_cand(session.subgraph_pools[0][i]);
                } else {
                    std::vector<ScheduleTree> per_sg(static_cast<size_t>(num_subgraphs));
                    for (int s = 0; s < num_subgraphs; ++s) {
                        const auto &p = session.subgraph_pools[static_cast<size_t>(s)];
                        per_sg[static_cast<size_t>(s)] = p[i % p.size()];
                    }
                    push_cand(graft_or_single_tree(session.dag, per_sg));
                }
            }
            if (!batch.empty()) {
                ScheduleTree recomp_top1 = batch[0];
                inline_cheaper_to_recompute(recomp_top1, session.dag);
                apply_hardware_binding_and_legality(
                    recomp_top1, session.dag, session.trace, session.target, hw,
                    session.options.tuning.grammar);
                push_cand(std::move(recomp_top1));
            }
            if (num_subgraphs >= 2) {
                std::vector<ScheduleTree> sw_per_sg(static_cast<size_t>(num_subgraphs));
                bool any_sw = false;
                for (int s = 0; s < num_subgraphs; ++s) {
                    sw_per_sg[static_cast<size_t>(s)] =
                        session.subgraph_pools[static_cast<size_t>(s)][0];
                    for (const ScheduleTree &sc : session.subgraph_pools[static_cast<size_t>(s)]) {
                        const bool has_sw = std::any_of(
                            sc.funcs.begin(), sc.funcs.end(), [](const FuncScheduleSpec &fs) {
                                return std::any_of(
                                    fs.virtual_nodes.begin(), fs.virtual_nodes.end(),
                                    [](const VirtualStageSpec &vn) {
                                        return vn.kind == VirtualNodeKind::SelfWrapRoot;
                                    });
                            });
                        if (has_sw) {
                            sw_per_sg[static_cast<size_t>(s)] = sc;
                            any_sw = true;
                            break;
                        }
                    }
                }
                if (any_sw) {
                    ScheduleTree sw_comp = graft_or_single_tree(session.dag, sw_per_sg);
                    push_cand(sw_comp);
                    inline_cheaper_to_recompute(sw_comp, session.dag);
                    apply_hardware_binding_and_legality(
                        sw_comp, session.dag, session.trace, session.target, hw,
                        session.options.tuning.grammar);
                    push_cand(std::move(sw_comp));
                }
            }
            push_cand(all_root_recomp);
            push_cand(session.baseline_tree);

            if (!batch.empty() && !session.timer.expired(phase4_reserve)) {
                const double b_sec =
                    (std::max)(1.5, (session.timer.remaining_sec() - phase4_reserve) * 0.65);
                const double t0 = session.timer.elapsed_sec();
                const std::vector<CandidateRunResult> res = evaluate_candidates_batch(
                    session.pipeline, batch, session.dag, session.target, hw, session.options,
                    /*collect_profile_counters=*/false, b_sec);
                record_batch_summary(
                    session.decision_log, "groups_single_screen", static_cast<int>(batch.size()),
                    b_sec, session.timer.elapsed_sec() - t0, res);
                record_whole_pipeline_batch(session, batch, res);

                if (num_subgraphs >= 2 && !session.timer.expired(phase4_reserve + 0.8)) {
                    std::vector<std::pair<double, size_t>> screen_ranked;
                    for (size_t i = 0; i < batch.size() && i < res.size(); ++i) {
                        if (res[i].succeeded && res[i].wall_time_ns > 0.0 &&
                            std::isfinite(res[i].wall_time_ns)) {
                            screen_ranked.emplace_back(res[i].wall_time_ns, i);
                        }
                    }
                    std::sort(screen_ranked.begin(), screen_ranked.end());
                    std::vector<ScheduleTree> cross_batch;
                    const ScheduleTree &best_c =
                        screen_ranked.empty() ? session.best_tree : batch[screen_ranked[0].second];
                    for (size_t rk = 1; rk < std::min<size_t>(4, screen_ranked.size()); ++rk) {
                        const ScheduleTree &alt_c = batch[screen_ranked[rk].second];
                        for (int s = 0; s < num_subgraphs && cross_batch.size() < 6; ++s) {
                            std::vector<ScheduleTree> per_sg(
                                static_cast<size_t>(num_subgraphs), best_c);
                            per_sg[static_cast<size_t>(s)] = alt_c;
                            ScheduleTree crossed = graft_or_single_tree(session.dag, per_sg);
                            if (session.evaluated_hashes.insert(crossed.structural_hash()).second) {
                                cross_batch.push_back(std::move(crossed));
                            }
                        }
                    }
                    if (!cross_batch.empty()) {
                        const double c_sec =
                            (std::max)(1.0, (session.timer.remaining_sec() - phase4_reserve) * 0.55);
                        const double tc0 = session.timer.elapsed_sec();
                        const std::vector<CandidateRunResult> c_res = evaluate_candidates_batch(
                            session.pipeline, cross_batch, session.dag, session.target, hw,
                            session.options, /*collect_profile_counters=*/false, c_sec);
                        record_batch_summary(
                            session.decision_log, "groups_screen_crossover",
                            static_cast<int>(cross_batch.size()),
                            c_sec, session.timer.elapsed_sec() - tc0, c_res);
                        record_whole_pipeline_batch(session, cross_batch, c_res);
                    }
                }
            }
        } else {
            std::vector<ScheduleTree> top1_per_sg(static_cast<size_t>(num_subgraphs));
            std::vector<ScheduleTree> top2_per_sg(static_cast<size_t>(num_subgraphs));
            for (int s = 0; s < num_subgraphs; ++s) {
                top1_per_sg[static_cast<size_t>(s)] =
                    session.subgraph_pools[static_cast<size_t>(s)][0];
                top2_per_sg[static_cast<size_t>(s)] =
                    session.subgraph_pools[static_cast<size_t>(s)].size() > 1 ?
                        session.subgraph_pools[static_cast<size_t>(s)][1] :
                        session.subgraph_pools[static_cast<size_t>(s)][0];
            }

            const std::vector<SubgraphIsoGroup> iso_groups =
                build_subgraph_isomorphism_groups(session.dag, session.subgraphs, hw);
            std::map<int, const SubgraphIsoGroup *> rep_to_iso_group;
            std::set<int> non_rep_isomorphic_subgraphs;
            for (const SubgraphIsoGroup &grp : iso_groups) {
                rep_to_iso_group[grp.representative_sg] = &grp;
                for (int member : grp.member_subgraphs) {
                    if (member != grp.representative_sg) {
                        non_rep_isomorphic_subgraphs.insert(member);
                    }
                }
            }

            auto sg_has_red_or_scatter = [&](int s) -> bool {
                for (int fidx : session.subgraphs[static_cast<size_t>(s)].func_indices) {
                    if (fidx >= 0 && fidx < static_cast<int>(session.dag.nodes.size())) {
                        for (const StageAnalysis &sa : session.dag.nodes[fidx].stages) {
                            if (sa.has_scatter_store || !sa.rvars.empty()) {
                                return true;
                            }
                        }
                    }
                }
                return false;
            };

            std::vector<int> runnable_sgs;
            for (int s : heavy_sgs) {
                if (non_rep_isomorphic_subgraphs.count(s) == 0) {
                    runnable_sgs.push_back(s);
                }
            }
            std::stable_sort(runnable_sgs.begin(), runnable_sgs.end(), [&](int a, int b) {
                if (is_gpu) {
                    const bool ra = sg_has_red_or_scatter(a);
                    const bool rb = sg_has_red_or_scatter(b);
                    if (ra != rb) {
                        return ra;
                    }
                }
                return sg_pts(a) > sg_pts(b);
            });
            if (session.dag.nodes.size() >= 24 && runnable_sgs.size() > 5) {
                runnable_sgs.resize(5);
            }

            Options iso_opts = session.options;
            iso_opts.tuning.search.timing_min_sec =
                (std::min)(0.03, session.options.tuning.search.timing_min_sec);
            iso_opts.tuning.search.gpu_timing_min_sec =
                (std::min)(0.08, session.options.tuning.search.gpu_timing_min_sec);
            const double iso_total_budget =
                (std::max)(1.5, (session.timer.remaining_sec() - phase4_reserve) * 0.45);
            const double iso_deadline = session.timer.elapsed_sec() + iso_total_budget;

            for (size_t oi = 0; oi < runnable_sgs.size(); ++oi) {
                const int s = runnable_sgs[oi];
                const auto &pool = session.subgraph_pools[static_cast<size_t>(s)];
                if (pool.size() <= 1 || session.timer.elapsed_sec() >= iso_deadline - 0.3) {
                    continue;
                }
                if (!can_isolate_subgraph(
                        session.pipeline, session.dag, pool[0], s, session.target, hw,
                        iso_opts.tuning)) {
                    continue;
                }
                const size_t k_cap = (std::min)(size_t{6}, pool.size());
                std::vector<ScheduleTree> sg_batch(
                    pool.begin(), pool.begin() + static_cast<ptrdiff_t>(k_cap));
                const double rem_iso = (std::max)(0.8, iso_deadline - session.timer.elapsed_sec());
                const double slice_sec =
                    (std::max)(0.8, rem_iso / static_cast<double>(runnable_sgs.size() - oi));
                const double t0 = session.timer.elapsed_sec();
                const std::vector<CandidateRunResult> sg_res = evaluate_candidates_batch(
                    session.pipeline, sg_batch, session.dag, session.target, hw, iso_opts,
                    /*collect_profile_counters=*/false, slice_sec,
                    /*isolated_subgraph_id=*/s, /*enforce_batch_hard_cap=*/true);
                record_batch_summary(
                    session.decision_log, "groups_iso_sg_" + std::to_string(s),
                    static_cast<int>(sg_batch.size()), slice_sec,
                    session.timer.elapsed_sec() - t0, sg_res);

                std::vector<std::pair<double, size_t>> scored;
                for (size_t i = 0; i < sg_res.size(); ++i) {
                    if (sg_res[i].timed_out && sg_res[i].error_message == "Batch budget expired") {
                        continue;
                    }
                    ++session.total_evaluations;
                    if (sg_res[i].succeeded && sg_res[i].wall_time_ns > 0.0 &&
                        std::isfinite(sg_res[i].wall_time_ns)) {
                        scored.emplace_back(sg_res[i].wall_time_ns, i);
                    }
                }
                if (!scored.empty()) {
                    std::sort(scored.begin(), scored.end());
                    const ScheduleTree &win1 = sg_batch[scored[0].second];
                    const ScheduleTree &win2 =
                        scored.size() > 1 ? sg_batch[scored[1].second] : win1;
                    top1_per_sg[static_cast<size_t>(s)] = win1;
                    top2_per_sg[static_cast<size_t>(s)] = win2;

                    auto git = rep_to_iso_group.find(s);
                    if (git != rep_to_iso_group.end() && git->second->member_subgraphs.size() > 1) {
                        for (int peer : git->second->member_subgraphs) {
                            if (peer == s ||
                                session.subgraph_pools[static_cast<size_t>(peer)].empty()) {
                                continue;
                            }
                            const int peer_v1 = transfer_isomorphic_winner_variant(
                                session.dag, session.subgraphs[static_cast<size_t>(s)], win1,
                                session.subgraphs[static_cast<size_t>(peer)],
                                session.subgraph_pools[static_cast<size_t>(peer)]);
                            top1_per_sg[static_cast<size_t>(peer)] =
                                session.subgraph_pools[static_cast<size_t>(peer)]
                                                      [static_cast<size_t>(peer_v1)];
                            const int peer_v2 = transfer_isomorphic_winner_variant(
                                session.dag, session.subgraphs[static_cast<size_t>(s)], win2,
                                session.subgraphs[static_cast<size_t>(peer)],
                                session.subgraph_pools[static_cast<size_t>(peer)]);
                            top2_per_sg[static_cast<size_t>(peer)] =
                                session.subgraph_pools[static_cast<size_t>(peer)]
                                                      [static_cast<size_t>(peer_v2)];
                        }
                    }
                }
            }

            std::vector<ScheduleTree> seed_composites;
            auto push_seed = [&](ScheduleTree cand) {
                if (session.evaluated_hashes.insert(cand.structural_hash()).second) {
                    seed_composites.push_back(std::move(cand));
                }
            };
            push_seed(graft_or_single_tree(session.dag, top1_per_sg));
            {
                ScheduleTree recomp_top1 = graft_or_single_tree(session.dag, top1_per_sg);
                inline_cheaper_to_recompute(recomp_top1, session.dag);
                apply_hardware_binding_and_legality(
                    recomp_top1, session.dag, session.trace, session.target, hw,
                    session.options.tuning.grammar);
                push_seed(std::move(recomp_top1));
            }
            const bool large_dag =
                (session.dag.nodes.size() >= 36 && session.subgraphs.size() >= 6);
            if (!large_dag) {
                for (size_t k = 0; k < std::min<size_t>(2, runnable_sgs.size()); ++k) {
                    std::vector<ScheduleTree> alt = top1_per_sg;
                    const int s = runnable_sgs[k];
                    alt[static_cast<size_t>(s)] = top2_per_sg[static_cast<size_t>(s)];
                    push_seed(graft_or_single_tree(session.dag, alt));
                }
                push_seed(graft_or_single_tree(session.dag, top2_per_sg));
            }
            push_seed(all_root_recomp);
            if (!large_dag) {
                push_seed(session.baseline_tree);
            }

            std::vector<ScheduleTree> sw_per_sg = top1_per_sg;
            bool any_sw = false;
            for (int s = 0; s < num_subgraphs; ++s) {
                for (const ScheduleTree &sc : session.subgraph_pools[static_cast<size_t>(s)]) {
                    const bool has_sw = std::any_of(
                        sc.funcs.begin(), sc.funcs.end(), [](const FuncScheduleSpec &fs) {
                            return std::any_of(
                                fs.virtual_nodes.begin(), fs.virtual_nodes.end(),
                                [](const VirtualStageSpec &vn) {
                                    return vn.kind == VirtualNodeKind::SelfWrapRoot;
                                });
                        });
                    if (has_sw) {
                        sw_per_sg[static_cast<size_t>(s)] = sc;
                        any_sw = true;
                        break;
                    }
                }
            }
            if (any_sw) {
                push_seed(graft_or_single_tree(session.dag, sw_per_sg));
            }
            if (!seed_composites.empty() && !session.timer.expired(1.5)) {
                const double g_sec = (std::max)(2.0,
                                                (session.timer.remaining_sec() -
                                                 (std::min)(phase4_reserve, session.timer.remaining_sec() * 0.5)) *
                                                    0.6);
                const double t0 = session.timer.elapsed_sec();
                const std::vector<CandidateRunResult> g_res = evaluate_candidates_batch(
                    session.pipeline, seed_composites, session.dag, session.target, hw,
                    session.options, /*collect_profile_counters=*/false, g_sec);
                record_batch_summary(
                    session.decision_log, "groups_grafted_seeds",
                    static_cast<int>(seed_composites.size()), g_sec,
                    session.timer.elapsed_sec() - t0, g_res);
                record_whole_pipeline_batch(session, seed_composites, g_res);
            }
        }

        if (session.decision_log != nullptr) {
            session.decision_log->record_phase(
                "phase3g_isolated_and_seeds", session.timer.elapsed_sec() - t_g0, session.timer);
        }
    }
};

// Stage 2: Iterative tactical group merging (`TacticRegistry` + `MemoizedGroupEvaluator`) +
// counter/group bottleneck attribution.
class TacticalGroupMergeStage final : public SearchStage {
public:
    explicit TacticalGroupMergeStage(const TacticRegistry *registry)
        : registry_(registry != nullptr ? registry : &TacticRegistry::default_registry()) {
    }

    std::string_view name() const override {
        return "TacticalGroupMerge";
    }

    void run(SearchSession &session) override {
        const HardwareProfile &hw = session.hw_model.raw_profile;
        const int num_subgraphs = static_cast<int>(session.subgraphs.size());
        const double phase4_reserve = phase4_reserve_sec_for(session.options);
        const double t_gm = session.timer.elapsed_sec();
        int merge_rounds = 0;

        MemoizedGroupEvaluator memo_group_eval(
            session.pipeline, session.dag, session.target, session.hw_model, session.options);
        if (num_subgraphs >= 3 && !session.timer.expired(phase4_reserve + 1.5)) {
            memo_group_eval.evaluate_batch(
                {session.best_tree}, session.timer, phase4_reserve + 0.5,
                session.total_evaluations, session.decision_log);
        }

        for (int pass = 0; pass < 2 && !session.timer.expired(phase4_reserve + 1.0); ++pass) {
            TacticalContext tctx{session.dag,
                                 session.trace,
                                 session.target,
                                 session.hw_model,
                                 session.options.tuning,
                                 session.best_metrics.empty() ? nullptr : &session.best_metrics};
            std::vector<ScheduleTree> raw_moves =
                registry_->propose_candidates(tctx, session.best_tree);
            std::vector<ScheduleTree> merge_batch;
            for (ScheduleTree &mv : raw_moves) {
                if (merge_batch.size() >= 10) {
                    break;
                }
                if (session.evaluated_hashes.insert(mv.structural_hash()).second) {
                    merge_batch.push_back(std::move(mv));
                }
            }
            if (merge_batch.empty()) {
                break;
            }

            std::vector<ScheduleTree> finalists_to_confirm = merge_batch;
            if (num_subgraphs >= 3 && merge_batch.size() > 2) {
                const auto group_scores = memo_group_eval.evaluate_batch(
                    merge_batch, session.timer, phase4_reserve + 0.8,
                    session.total_evaluations, session.decision_log);
                std::vector<std::pair<double, size_t>> ranked;
                for (size_t i = 0; i < merge_batch.size() && i < group_scores.size(); ++i) {
                    if (group_scores[i].succeeded && std::isfinite(group_scores[i].estimated_ns)) {
                        ranked.emplace_back(group_scores[i].estimated_ns, i);
                    }
                }
                if (!ranked.empty()) {
                    std::sort(ranked.begin(), ranked.end());
                    finalists_to_confirm.clear();
                    for (size_t k = 0; k < std::min<size_t>(2, ranked.size()); ++k) {
                        finalists_to_confirm.push_back(merge_batch[ranked[k].second]);
                    }
                }
            }
            if (finalists_to_confirm.empty() || session.timer.expired(phase4_reserve + 0.5)) {
                break;
            }
            const double m_sec =
                (std::max)(1.5, (session.timer.remaining_sec() - phase4_reserve) * 0.7);
            const double t0 = session.timer.elapsed_sec();
            const std::vector<CandidateRunResult> m_res = evaluate_candidates_batch(
                session.pipeline, finalists_to_confirm, session.dag, session.target, hw,
                session.options, /*collect_profile_counters=*/false, m_sec);
            record_batch_summary(
                session.decision_log, "groups_merge_round" + std::to_string(pass),
                static_cast<int>(finalists_to_confirm.size()), m_sec,
                session.timer.elapsed_sec() - t0, m_res);
            ++merge_rounds;
            if (!record_whole_pipeline_batch(session, finalists_to_confirm, m_res)) {
                break;
            }
        }
        if (session.decision_log != nullptr) {
            session.decision_log->record_phase(
                "phase3g_group_merges", session.timer.elapsed_sec() - t_gm, session.timer,
                "rounds=" + std::to_string(merge_rounds) +
                    ", group_hits=" + std::to_string(memo_group_eval.cache_hits()));
        }

        // Populate instruction/thread counters via `Target::Profile` on compact CPU DAGs,
        // falling back to isolated per-group timing when `Target::Profile` is unavailable.
        if (!session.hw_model.caps.is_gpu && session.dag.nodes.size() < 22 &&
            !schedule_uses_profiler_incompatible_feature(session.best_tree, session.hw_model.caps) &&
            !session.timer.expired(3.0)) {
            const CandidateRunResult prof = evaluate_candidate(
                session.pipeline, session.best_tree, session.dag, session.target, hw,
                session.options, /*collect_profile_counters=*/true,
                (std::max)(1.5, session.timer.remaining_sec() - 2.0));
            ++session.total_evaluations;
            if (prof.succeeded && !prof.func_metrics.empty()) {
                session.best_metrics = prof.func_metrics;
                record_surrogate_obs(session.surrogate, session.best_tree, session.dag, prof, hw);
            }
        }
        if (session.best_metrics.empty()) {
            measure_group_profile_metrics(
                session.pipeline, session.dag, session.best_tree, session.target, hw,
                session.options, session.timer, /*reserve_sec=*/2.5,
                session.total_evaluations, session.best_metrics, session.decision_log);
        }
    }

private:
    const TacticRegistry *registry_ = nullptr;
};

// Stage 3: Bottleneck-directed CEGAR coordinate descent (`TacticRegistry::cegar_registry()` +
// `SurrogateModel` ranking + Pareto runner-up crossover).
class BottleneckCEGARStage final : public SearchStage {
public:
    explicit BottleneckCEGARStage(const TacticRegistry *cegar_registry)
        : cegar_registry_(cegar_registry != nullptr ? cegar_registry : &TacticRegistry::cegar_registry()) {
    }

    std::string_view name() const override {
        return "BottleneckCEGAR";
    }

    void run(SearchSession &session) override {
        if (session.surrogate == nullptr) {
            return;
        }
        const double t_p4 = session.timer.elapsed_sec();
        int p4_rounds = 0;
        while (true) {
            const double before_ns = session.best_score_ns;
            const double confirm_reserve_sec = observed_full_compile_sec(session.decision_log);
            if (run_one_cegar_round(session, p4_rounds, confirm_reserve_sec) == 0) {
                break;
            }
            ++p4_rounds;
            if (session.best_score_ns < before_ns && !session.hw_model.caps.is_gpu &&
                !schedule_uses_profiler_incompatible_feature(session.best_tree, session.hw_model.caps) &&
                !session.timer.expired(confirm_reserve_sec + 1.5)) {
                const CandidateRunResult prof = evaluate_candidate(
                    session.pipeline, session.best_tree, session.dag, session.target,
                    session.hw_model.raw_profile, session.options,
                    /*collect_profile_counters=*/true, session.timer.remaining_sec() - confirm_reserve_sec);
                ++session.total_evaluations;
                if (prof.succeeded && !prof.func_metrics.empty()) {
                    session.best_metrics = prof.func_metrics;
                    record_surrogate_obs(session.surrogate, session.best_tree, session.dag, prof,
                                         session.hw_model.raw_profile);
                }
            }
        }
        if (session.decision_log != nullptr) {
            session.decision_log->record_phase(
                "phase4_coordinate_descent", session.timer.elapsed_sec() - t_p4, session.timer,
                "rounds=" + std::to_string(p4_rounds));
        }
    }

private:
    const TacticRegistry *cegar_registry_ = nullptr;

    static std::vector<int> rank_bottlenecks(
        const FuncGraphInfo &dag,
        const ScheduleTree &best_tree,
        const std::map<std::string, FuncProfileMetrics> &best_metrics,
        int max_bottlenecks) {
        struct Entry {
            int node_idx = 0;
            double cost_ns = 0.0;
        };
        std::vector<Entry> ranked;
        ranked.reserve(dag.nodes.size());
        for (size_t i = 0; i < dag.nodes.size(); ++i) {
            const FuncNode &node = dag.nodes[i];
            if (node.is_extern) {
                continue;
            }
            double cost = 0.0;
            auto mit = best_metrics.find(node.name);
            if (mit != best_metrics.end()) {
                cost = mit->second.time_ns + mit->second.device_copy_time_ns;
            }
            if (cost <= 0.0) {
                const FuncScheduleSpec *spec = best_tree.find_func(node.name);
                if (spec != nullptr && spec->placement != PlacementKind::ComputeInline) {
                    cost = spec->est_roofline_ns * 1e-3;
                }
            }
            if (cost > 0.0) {
                ranked.push_back(Entry{static_cast<int>(i), cost});
            }
        }
        std::stable_sort(ranked.begin(), ranked.end(),
                         [](const Entry &a, const Entry &b) { return a.cost_ns > b.cost_ns; });
        const size_t keep =
            (std::min)(static_cast<size_t>((std::max)(1, max_bottlenecks)), ranked.size());
        std::vector<int> out;
        out.reserve(keep);
        for (size_t i = 0; i < keep; ++i) {
            out.push_back(ranked[i].node_idx);
        }
        return out;
    }

    static void append_pareto_crossover(const ScheduleTree &best_tree,
                                        const FuncGraphInfo &dag,
                                        const std::vector<TimedCandidate> &timed_candidates,
                                        std::vector<ScheduleMove> &out) {
        if (timed_candidates.size() < 2) {
            return;
        }
        const uint64_t best_h = best_tree.structural_hash();
        const ScheduleTree *runner_up = nullptr;
        double best_alt_ns = std::numeric_limits<double>::infinity();
        for (const TimedCandidate &tc : timed_candidates) {
            if (tc.wall_time_ns > 0.0 && tc.wall_time_ns < best_alt_ns &&
                tc.tree.structural_hash() != best_h &&
                tc.tree.funcs.size() == best_tree.funcs.size()) {
                best_alt_ns = tc.wall_time_ns;
                runner_up = &tc.tree;
            }
        }
        if (!runner_up) {
            return;
        }
        auto has_attached_upstream = [](const ScheduleTree &t, const std::string &fn) {
            for (const FuncScheduleSpec &fs : t.funcs) {
                if (fs.func_name != fn &&
                    (fs.compute_at_func == fn || fs.store_at_func == fn)) {
                    return true;
                }
            }
            return false;
        };

        ScheduleTree crossed = best_tree;
        std::set<std::string> mutated;
        int target_sg = 0;
        std::string first_fn;
        for (size_t i = 0; i < dag.nodes.size(); ++i) {
            const FuncScheduleSpec &fa = best_tree.funcs[i];
            const FuncScheduleSpec &fb = runner_up->funcs[i];
            if (fa.has_lock(ScheduleLock::Stages) || fa.placement != PlacementKind::ComputeRoot ||
                fb.placement != PlacementKind::ComputeRoot ||
                has_attached_upstream(best_tree, dag.nodes[i].name) ||
                has_attached_upstream(*runner_up, dag.nodes[i].name)) {
                continue;
            }
            if (fa.tile_x != fb.tile_x || fa.tile_y != fb.tile_y ||
                fa.unroll_factor != fb.unroll_factor ||
                fa.gpu_max_registers != fb.gpu_max_registers) {
                crossed.funcs[i] = fb;
                mutated.insert(dag.nodes[i].name);
                target_sg = dag.nodes[i].subgraph_id;
                if (first_fn.empty()) {
                    first_fn = dag.nodes[i].name;
                }
            }
        }
        if (!mutated.empty()) {
            out.push_back(ScheduleMove{
                "Crossover", first_fn, std::move(crossed), 0.0, target_sg, std::move(mutated)});
        }
    }

    static double predict_move_ns(const SurrogateModel &surrogate,
                                  const ScheduleMove &mv,
                                  const FuncGraphInfo &dag,
                                  const TraceReport *trace,
                                  const HardwareModel &hw_model,
                                  const std::map<std::string, FuncProfileMetrics> &best_metrics) {
        const ScheduleDiagnosis diag = analyze_schedule_state(dag, trace, mv.candidate, hw_model);
        const HardwareProfile &hw = hw_model.raw_profile;
        double total_ns = 0.0;
        for (size_t i = 0; i < dag.nodes.size(); ++i) {
            const FuncNode &node = dag.nodes[i];
            const FuncScheduleSpec *spec = mv.candidate.find_func(node.name);
            if (spec == nullptr || spec->placement == PlacementKind::ComputeInline) {
                continue;
            }
            const bool is_mutated = mv.mutated_funcs.count(node.name) > 0;
            const FuncProfileMetrics *m_ptr = nullptr;
            if (!is_mutated) {
                auto it = best_metrics.find(node.name);
                if (it != best_metrics.end()) {
                    m_ptr = &it->second;
                }
            }
            const EvaluatedFuncState *eval_st =
                i < diag.funcs.size() ? &diag.funcs[i] : nullptr;
            const auto feat = SurrogateModel::extract_features(*spec, node, m_ptr, hw, eval_st);
            if (is_mutated) {
                total_ns += surrogate.predict_func_candidate_score_ns(node.name, *spec, feat);
            } else {
                total_ns += surrogate.predict_ns(feat);
            }
        }
        return total_ns;
    }

    int run_one_cegar_round(SearchSession &session, int round, double reserve_sec) const {
        const SearchTuningConfig &stune = session.options.tuning.search;
        const HardwareProfile &hw = session.hw_model.raw_profile;
        TraceReport empty_trace;
        const TraceReport &trace_ref = session.trace != nullptr ? *session.trace : empty_trace;

        session.surrogate->fit(stune.nnls_ridge_lambda, stune.surrogate_mode);
        const std::vector<int> bottleneck_indices = rank_bottlenecks(
            session.dag, session.best_tree, session.best_metrics, stune.nnls_top_bottlenecks);

        if (session.decision_log != nullptr) {
            double total_prof_ns = 0.0;
            for (const auto &kv : session.best_metrics) {
                total_prof_ns += kv.second.time_ns + kv.second.device_copy_time_ns;
            }
            for (int bidx : bottleneck_indices) {
                const FuncNode &bn = session.dag.nodes[static_cast<size_t>(bidx)];
                const FuncScheduleSpec *bs = session.best_tree.find_func(bn.name);
                double p_ns = 0.0;
                if (auto mit = session.best_metrics.find(bn.name); mit != session.best_metrics.end()) {
                    p_ns = mit->second.time_ns + mit->second.device_copy_time_ns;
                }
                const char *pl_str = "ComputeRoot";
                if (bs != nullptr) {
                    switch (bs->placement) {
                    case PlacementKind::ComputeInline:
                        pl_str = "ComputeInline";
                        break;
                    case PlacementKind::ComputeRoot:
                        pl_str = "ComputeRoot";
                        break;
                    case PlacementKind::ComputeAt:
                        pl_str = "ComputeAt";
                        break;
                    case PlacementKind::StoreAtComputeAt:
                        pl_str = "StoreAtComputeAt";
                        break;
                    }
                }
                session.decision_log->bottlenecks.push_back(BottleneckFuncEntry{
                    bn.name,
                    bn.subgraph_id,
                    pl_str,
                    p_ns * 1e-6,
                    total_prof_ns > 0.0 ? (100.0 * p_ns / total_prof_ns) : 0.0,
                    bs != nullptr ? (bs->est_roofline_ns * 1e-6) : 0.0});
            }
        }

        if (session.timer.expired(1.5 + reserve_sec)) {
            aslog(1) << "ProfileGuided [Phase 4]: skipping hardware coordinate descent (remaining budget "
                     << session.timer.remaining_sec() << "s).\n";
            return 0;
        }

        TacticalContext tctx{session.dag,
                             session.trace,
                             session.target,
                             session.hw_model,
                             session.options.tuning,
                             &session.best_metrics,
                             &session.baseline_tree,
                             &bottleneck_indices};
        std::vector<ScheduleMove> raw_moves =
            cegar_registry_->propose_raw_moves(tctx, session.best_tree);
        append_pareto_crossover(session.best_tree, session.dag, session.timed_candidates, raw_moves);

        const int num_subgraphs = (std::max)(1, static_cast<int>(session.dag.subgraphs.size()));
        std::vector<ScheduleMove> feasible_neighbors;
        std::set<uint64_t> neighbor_hashes = session.evaluated_hashes;
        neighbor_hashes.insert(session.best_tree.structural_hash());

        for (ScheduleMove &mv : raw_moves) {
            const int sg_id = std::clamp(mv.subgraph_id, 0, num_subgraphs - 1);
            apply_hardware_binding_and_legality(
                mv.candidate, session.dag, &trace_ref, session.target, hw,
                session.options.tuning.grammar);
            PruneDecision pd = evaluate_and_prune_subgraph(
                mv.candidate, session.dag, trace_ref, sg_id, session.target, hw,
                session.options.memory_limit_bytes, session.options.tuning);
            if (!pd.feasible) {
                continue;
            }
            if (!neighbor_hashes.insert(mv.candidate.structural_hash()).second) {
                continue;
            }
            mv.estimated_delta_ns = predict_move_ns(
                *session.surrogate, mv, session.dag, session.trace, session.hw_model,
                session.best_metrics);
            feasible_neighbors.push_back(std::move(mv));
        }

        std::stable_sort(feasible_neighbors.begin(), feasible_neighbors.end(),
                         [](const ScheduleMove &a, const ScheduleMove &b) {
                             return a.estimated_delta_ns < b.estimated_delta_ns;
                         });

        aslog(1) << "ProfileGuided [Phase 4]: evaluating up to " << feasible_neighbors.size()
                 << " counter-guided neighbors ranked by NNLS ("
                 << session.surrogate->num_observations() << " observations).\n";

        const size_t max_cd_evals =
            (std::min)(static_cast<size_t>((std::max)(1, stune.nnls_max_neighbors)),
                       feasible_neighbors.size());
        if (max_cd_evals == 0 || session.timer.expired(1.0 + reserve_sec)) {
            if (session.decision_log != nullptr) {
                for (const ScheduleMove &pn : feasible_neighbors) {
                    session.decision_log->rewrites.push_back(RewriteProposalEntry{
                        pn.tactic_name,
                        std::vector<std::string>(pn.mutated_funcs.begin(), pn.mutated_funcs.end()),
                        pn.estimated_delta_ns * 1e-6,
                        false,
                        -1.0,
                        false,
                        "skipped_budget"});
                }
            }
            return 0;
        }

        std::vector<ScheduleTree> cd_batch;
        cd_batch.reserve(max_cd_evals);
        for (size_t idx = 0; idx < max_cd_evals; ++idx) {
            cd_batch.push_back(feasible_neighbors[idx].candidate);
            session.evaluated_hashes.insert(feasible_neighbors[idx].candidate.structural_hash());
        }

        const double cd_budget =
            (std::max)(1.5, session.timer.remaining_sec() - 0.8 - reserve_sec);
        const double t_cd0 = session.timer.elapsed_sec();
        const std::vector<CandidateRunResult> cd_results = evaluate_candidates_batch(
            session.pipeline, cd_batch, session.dag, session.target, hw, session.options,
            /*collect_profile_counters=*/false, cd_budget);
        record_batch_summary(
            session.decision_log, "phase4_round" + std::to_string(round),
            static_cast<int>(cd_batch.size()), cd_budget,
            session.timer.elapsed_sec() - t_cd0, cd_results);

        int measured = 0;
        for (size_t idx = 0; idx < feasible_neighbors.size(); ++idx) {
            const ScheduleMove &pn = feasible_neighbors[idx];
            if (idx >= cd_results.size()) {
                break;
            }
            const CandidateRunResult &res = cd_results[idx];
            if (res.timed_out && res.error_message == "Batch budget expired") {
                if (session.decision_log != nullptr) {
                    session.decision_log->rewrites.push_back(RewriteProposalEntry{
                        pn.tactic_name,
                        std::vector<std::string>(pn.mutated_funcs.begin(), pn.mutated_funcs.end()),
                        pn.estimated_delta_ns * 1e-6,
                        false,
                        -1.0,
                        false,
                        "batch_budget_expired"});
                }
                continue;
            }
            ++session.total_evaluations;
            ++measured;
            if (!res.succeeded || res.wall_time_ns <= 0.0) {
                if (session.decision_log != nullptr) {
                    session.decision_log->rewrites.push_back(RewriteProposalEntry{
                        pn.tactic_name,
                        std::vector<std::string>(pn.mutated_funcs.begin(), pn.mutated_funcs.end()),
                        pn.estimated_delta_ns * 1e-6,
                        true,
                        -1.0,
                        false,
                        res.timed_out ? "timed_out" : "failed"});
                }
                continue;
            }
            session.timed_candidates.push_back(TimedCandidate{cd_batch[idx], res.wall_time_ns});
            const bool improved = (res.wall_time_ns < session.best_score_ns);
            if (improved) {
                aslog(1) << "ProfileGuided [Phase 4]: neighbor (" << pn.tactic_name
                         << ") improved wall_time " << (session.best_score_ns * 1e-6) << " ms -> "
                         << (res.wall_time_ns * 1e-6) << " ms.\n";
                session.best_score_ns = res.wall_time_ns;
                session.best_tree = cd_batch[idx];
            }
            if (session.decision_log != nullptr) {
                session.decision_log->rewrites.push_back(RewriteProposalEntry{
                    pn.tactic_name,
                    std::vector<std::string>(pn.mutated_funcs.begin(), pn.mutated_funcs.end()),
                    pn.estimated_delta_ns * 1e-6,
                    true,
                    res.wall_time_ns * 1e-6,
                    improved,
                    improved ? "accepted" : "slower"});
            }
        }
        return measured;
    }
};

// Stage 4: Runtime `.specialize()` guard confirmation + Phase 5 `EquivalenceVerifier` check.
class GuardAndConfirmStage final : public SearchStage {
    // Estimated cost of one equivalence verification, in full-pipeline compiles.
    static constexpr double kVerificationCompiles = 4.0;

public:
    std::string_view name() const override {
        return "GuardAndConfirm";
    }

    void run(SearchSession &session) override {
        const HardwareProfile &hw = session.hw_model.raw_profile;
        ScheduleTree emitted = session.best_tree;
        apply_hardware_binding_and_legality(
            emitted, session.dag, session.trace, session.target, hw,
            session.options.tuning.grammar);
        synthesize_fast_path_guards(
            emitted, session.dag, session.target, hw, session.options.tuning.grammar);

        const bool winner_measured =
            std::isfinite(session.best_score_ns) && session.best_score_ns > 0.0;
        if (!winner_measured) {
            session.best_tree = emitted;
        } else if (emitted.structural_hash() != session.best_tree.structural_hash() &&
                   !session.timer.expired(1.0)) {
            Options confirm_opts = session.options;
            confirm_opts.compile_specializations = true;
            const double t_cf = session.timer.elapsed_sec();
            const std::vector<CandidateRunResult> confirm = evaluate_candidates_batch(
                session.pipeline, {emitted, session.best_tree}, session.dag, session.target, hw,
                confirm_opts, /*collect_profile_counters=*/false, session.timer.remaining_sec());
            record_batch_summary(
                session.decision_log, "confirm_emitted", 2, session.timer.remaining_sec(),
                session.timer.elapsed_sec() - t_cf, confirm);
            const bool emitted_ok = confirm[0].succeeded && confirm[0].wall_time_ns > 0.0;
            const bool measured_ok = confirm[1].succeeded && confirm[1].wall_time_ns > 0.0;
            if (emitted_ok && (!measured_ok || confirm[0].wall_time_ns <= confirm[1].wall_time_ns)) {
                session.best_tree = emitted;
                session.best_score_ns = confirm[0].wall_time_ns;
            } else if (measured_ok) {
                session.best_score_ns = confirm[1].wall_time_ns;
            }
            aslog(1) << "ProfileGuided [Confirm]: emitted="
                     << (emitted_ok ? confirm[0].wall_time_ns * 1e-6 : -1.0)
                     << " ms, measured winner="
                     << (measured_ok ? confirm[1].wall_time_ns * 1e-6 : -1.0) << " ms.\n";
        }

        const double t_p5 = session.timer.elapsed_sec();
        EquivalenceResult eq;
        const double compile_sec = observed_full_compile_sec(session.decision_log);
        const bool affordable =
            compile_sec > 0.0 && session.timer.remaining_sec() >= kVerificationCompiles * compile_sec;
        if (!has_unsafe_race_directive(session.best_tree) && !affordable) {
            eq.equivalent = true;
            eq.mismatch_detail = "skipped_semantics_preserving";
            aslog(1) << "ProfileGuided [Phase 5]: skipping verification (" << kVerificationCompiles
                     << " x " << compile_sec << "s compiles do not fit in "
                     << session.timer.remaining_sec()
                     << "s); the winner uses only semantics-preserving directives.\n";
        } else {
            session.best_tree = select_verified_winner(session, eq);
        }
        session.equivalence_result = eq;

        if (session.decision_log != nullptr) {
            session.decision_log->record_phase(
                "phase5_equivalence_verify", session.timer.elapsed_sec() - t_p5, session.timer,
                eq.mismatch_detail);
            const bool has_best =
                std::isfinite(session.best_score_ns) && session.best_score_ns > 0.0;
            const bool has_base =
                std::isfinite(session.baseline_wall_ns) && session.baseline_wall_ns > 0.0;
            session.decision_log->outcome_mode = has_best ? "profile_guided" : "budget_fallback";
            session.decision_log->total_candidates_evaluated = session.total_evaluations;
            session.decision_log->best_wall_ms = has_best ? (session.best_score_ns * 1e-6) : -1.0;
            session.decision_log->baseline_wall_ms =
                has_base ? (session.baseline_wall_ns * 1e-6) : -1.0;
            session.decision_log->speedup_vs_baseline =
                (has_best && has_base) ? (session.baseline_wall_ns / session.best_score_ns) : -1.0;
            session.decision_log->equivalence_verified = eq.equivalent;
            session.decision_log->equivalence_note = eq.mismatch_detail;
        }
    }

private:
    static ScheduleTree select_verified_winner(SearchSession &session, EquivalenceResult &eq_out) {
        eq_out = verify_numerical_equivalence(
            session.pipeline, session.best_tree, session.dag, session.target, session.options);
        if (eq_out.equivalent) {
            aslog(1) << "ProfileGuided [Phase 5]: numerical equivalence verified (max_abs_err="
                     << eq_out.max_abs_err << ", max_rel_err=" << eq_out.max_rel_err << ").\n";
            return session.best_tree;
        }

        aslog(1) << "ProfileGuided [Phase 5]: primary winner failed equivalence ("
                 << eq_out.mismatch_detail << "); checking runner-up schedules.\n";

        std::stable_sort(session.timed_candidates.begin(), session.timed_candidates.end(),
                         [](const TimedCandidate &a, const TimedCandidate &b) {
                             return a.wall_time_ns < b.wall_time_ns;
                         });

        std::set<uint64_t> tried = {session.best_tree.structural_hash()};
        const double verify_sec = kVerificationCompiles * observed_full_compile_sec(session.decision_log);
        int checked = 0;
        for (const TimedCandidate &cand : session.timed_candidates) {
            if (checked >= 5 || session.timer.expired(0.2 + verify_sec)) {
                break;
            }
            if (!tried.insert(cand.tree.structural_hash()).second) {
                continue;
            }
            ++checked;
            EquivalenceResult cand_eq = verify_numerical_equivalence(
                session.pipeline, cand.tree, session.dag, session.target, session.options);
            if (cand_eq.equivalent) {
                aslog(1) << "ProfileGuided [Phase 5]: runner-up schedule passed equivalence (wall_time="
                         << (cand.wall_time_ns * 1e-6) << " ms).\n";
                session.best_score_ns = cand.wall_time_ns;
                eq_out = std::move(cand_eq);
                return cand.tree;
            }
        }

        const std::string primary_fail = eq_out.mismatch_detail;
        aslog(1) << "ProfileGuided [Phase 5]: falling back to conservative baseline schedule.\n";
        session.best_score_ns = session.baseline_wall_ns;
        eq_out = verify_numerical_equivalence(
            session.pipeline, session.baseline_tree, session.dag, session.target, session.options);
        if (eq_out.equivalent && !primary_fail.empty()) {
            eq_out.mismatch_detail = "baseline_fallback_after_equiv_fail: " + primary_fail;
        }
        return session.baseline_tree;
    }
};

}  // namespace

void SearchPipeline::add_stage(std::unique_ptr<SearchStage> stage) {
    if (stage != nullptr) {
        stages_.push_back(std::move(stage));
    }
}

void SearchPipeline::execute(SearchSession &session) const {
    for (const auto &st : stages_) {
        st->run(session);
    }
}

std::unique_ptr<SearchStage> make_analytical_seed_stage(const ScheduleTree *locked_seed) {
    return std::make_unique<AnalyticalSeedStage>(locked_seed);
}

std::unique_ptr<SearchStage> make_tactical_group_beam_stage(
    const TacticRegistry *registry,
    int max_rounds,
    int max_moves_per_round) {
    return std::make_unique<TacticalGroupBeamStage>(registry, max_rounds, max_moves_per_round);
}

std::unique_ptr<SearchStage> make_subgraph_group_screen_stage() {
    return std::make_unique<SubgraphGroupScreenStage>();
}

std::unique_ptr<SearchStage> make_tactical_group_merge_stage(const TacticRegistry *registry) {
    return std::make_unique<TacticalGroupMergeStage>(registry);
}

std::unique_ptr<SearchStage> make_bottleneck_cegar_stage(const TacticRegistry *cegar_registry) {
    return std::make_unique<BottleneckCEGARStage>(cegar_registry);
}

std::unique_ptr<SearchStage> make_guard_and_confirm_stage() {
    return std::make_unique<GuardAndConfirmStage>();
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
