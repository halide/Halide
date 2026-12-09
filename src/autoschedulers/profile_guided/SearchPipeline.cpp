#include "SearchPipeline.h"

#include "Candidates.h"
#include "RecomputeOrStore.h"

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
    : dag_(dag), hw_(hw), surrogate_(surrogate) {
}

CostEvaluation SurrogateCostEvaluator::evaluate(const ScheduleTree &candidate, double /*budget_sec*/) {
    CostEvaluation res;
    res.succeeded = true;
    double sum_ns = 0.0;
    const size_t n = std::min(dag_.nodes.size(), candidate.funcs.size());
    for (size_t i = 0; i < n; ++i) {
        const FuncNode &node = dag_.nodes[i];
        const FuncScheduleSpec &spec = candidate.funcs[i];
        if (node.is_extern || (node.is_wrapper && node.producers.empty()) ||
            (spec.placement == PlacementKind::ComputeInline && !node.is_output)) {
            continue;
        }
        const auto feats = SurrogateModel::extract_features(spec, node, nullptr, hw_);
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

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
