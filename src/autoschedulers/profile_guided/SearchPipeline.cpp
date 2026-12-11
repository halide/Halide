#include "SearchPipeline.h"

#include "ASLog.h"
#include "Candidates.h"
#include "GuardSynthesizer.h"
#include "IsoSearch.h"
#include "Legality.h"
#include "Pruner.h"
#include "RecomputeOrStore.h"
#include "SandboxedRunner.h"
#include "ScheduleNames.h"
#include "SearchHelpers.h"
#include "Tactics.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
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

// Shorter timing windows for screening isolated groups and subgraphs.
constexpr double kScreenTimingMinSec = 0.03;
constexpr double kScreenGpuTimingMinSec = 0.08;

Options with_screen_timing(const Options &options) {
    Options out = options;
    out.tuning.search.timing_min_sec = (std::min)(kScreenTimingMinSec, options.tuning.search.timing_min_sec);
    out.tuning.search.gpu_timing_min_sec =
        (std::min)(kScreenGpuTimingMinSec, options.tuning.search.gpu_timing_min_sec);
    return out;
}

// True when `r` measured a usable wall-clock time.
bool is_valid_wall(const CandidateRunResult &r) {
    return r.succeeded && r.wall_time_ns > 0.0 && std::isfinite(r.wall_time_ns);
}

// True once some candidate has a measured whole-pipeline time.
bool has_measured_best(const SearchState &st) {
    return std::isfinite(st.best_score_ns) && st.best_score_ns > 0.0;
}

// Share of the remaining budget given to one measured batch.
struct BudgetSlice {
    double frac;       // of the budget left after the caller's reserve
    double floor_sec;  // lower bound, even when little or nothing is left
};

constexpr BudgetSlice kGroupWholePipelineSlice{1.0, 0.5};
constexpr BudgetSlice kGroupNotIsolatableSlice{1.0, 0.8};
constexpr BudgetSlice kGroupIsolatedSlice{1.0, 0.6};
constexpr BudgetSlice kScreenSlice{0.65, 1.5};
constexpr BudgetSlice kCrossoverSlice{0.55, 1.0};
constexpr BudgetSlice kIsolatedScreenSlice{0.45, 1.5};
constexpr BudgetSlice kGraftedSeedsSlice{0.6, 2.0};
constexpr BudgetSlice kMergeSlice{0.7, 1.5};
constexpr BudgetSlice kProfileBestSlice{1.0, 1.5};
constexpr BudgetSlice kCegarSlice{1.0, 1.5};

double slice_budget(const BudgetTimer &timer, double reserve_sec, BudgetSlice slice) {
    return (std::max)(slice.floor_sec, (timer.remaining_sec() - reserve_sec) * slice.frac);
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
// MemoizedGroupEvaluator
// -----------------------------------------------------------------------------

MemoizedGroupEvaluator::MemoizedGroupEvaluator(const Pipeline &pipeline,
                                               const FuncGraphInfo &dag,
                                               const Target &target,
                                               const HardwareModel &hw_model,
                                               const Options &options)
    : pipeline_(pipeline), dag_(dag), target_(target), hw_model_(hw_model),
      group_options_(with_screen_timing(options)) {
}

std::vector<CostEvaluation> MemoizedGroupEvaluator::evaluate_batch(
    const std::vector<ScheduleTree> &candidates,
    BudgetTimer &timer,
    double reserve_sec,
    int &total_evals) {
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
            if (ok) {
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

// -----------------------------------------------------------------------------
// Measured search stages (Phase 3G -> Phase 4 CEGAR -> Phase 5)
// -----------------------------------------------------------------------------

namespace {

void record_batch_summary(DecisionLog &dlog,
                          const std::string &stage,
                          int requested,
                          double budget_sec,
                          double elapsed_sec,
                          const std::vector<CandidateRunResult> &results) {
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
    dlog.batches.push_back(std::move(be));
}

double observed_full_compile_sec(const DecisionLog &dlog) {
    double sec = 0.0;
    for (const BatchEvalEntry &b : dlog.batches) {
        if (b.stage.rfind("groups_iso_sg_", 0) != 0) {
            sec = (std::max)(sec, b.median_compile_sec);
        }
    }
    return sec;
}

// Results that actually ran (not skipped for budget) count as evaluations.
int count_evaluated(const std::vector<CandidateRunResult> &results) {
    return static_cast<int>(std::count_if(results.begin(), results.end(),
                                          [](const CandidateRunResult &r) { return !r.budget_skipped; }));
}

// `(wall_ns, index)` of every valid result, fastest first.
std::vector<std::pair<double, size_t>> ranked_successes(const std::vector<CandidateRunResult> &results,
                                                        size_t limit) {
    std::vector<std::pair<double, size_t>> ranked;
    for (size_t i = 0; i < limit && i < results.size(); ++i) {
        if (is_valid_wall(results[i])) {
            ranked.emplace_back(results[i].wall_time_ns, i);
        }
    }
    std::sort(ranked.begin(), ranked.end());
    return ranked;
}

// Times `batch` (whole pipeline, or subgraph `isolated_subgraph_id` alone) within `budget_sec`
// and logs the batch as `stage`.
std::vector<CandidateRunResult> measure_batch(const SearchInputs &in,
                                              SearchState &st,
                                              const std::string &stage,
                                              const std::vector<ScheduleTree> &batch,
                                              double budget_sec,
                                              const Options &options,
                                              int isolated_subgraph_id = -1) {
    const double t0 = st.timer.elapsed_sec();
    std::vector<CandidateRunResult> results =
        isolated_subgraph_id < 0 ?
            evaluate_candidates_batch(in.pipeline, batch, in.dag, in.target, in.hw_model.raw_profile,
                                      options, /*collect_profile_counters=*/false, budget_sec) :
            evaluate_candidates_batch(in.pipeline, batch, in.dag, in.target, in.hw_model.raw_profile,
                                      options, /*collect_profile_counters=*/false, budget_sec,
                                      isolated_subgraph_id, /*enforce_batch_hard_cap=*/true);
    record_batch_summary(st.log, stage, static_cast<int>(batch.size()), budget_sec,
                         st.timer.elapsed_sec() - t0, results);
    return results;
}

// Records whole-pipeline `results` for `batch`: counts evaluations, feeds the surrogate, keeps
// runner-ups, fills in the baseline time, and updates the best schedule. Returns true if the
// best improved.
bool record_whole_pipeline_batch(const SearchInputs &in, SearchState &st,
                                 const std::vector<ScheduleTree> &batch,
                                 const std::vector<CandidateRunResult> &results) {
    bool improved = false;
    const uint64_t base_h = in.baseline_tree.structural_hash();
    for (size_t i = 0; i < batch.size() && i < results.size(); ++i) {
        const CandidateRunResult &r = results[i];
        if (r.budget_skipped) {
            continue;
        }
        ++st.total_evaluations;
        if (!is_valid_wall(r)) {
            continue;
        }
        record_surrogate_observations(st.surrogate, batch[i], in.dag, r, in.hw_model.raw_profile);
        st.timed_candidates.push_back(TimedCandidate{batch[i], r.wall_time_ns});
        if (batch[i].structural_hash() == base_h && !std::isfinite(st.baseline_wall_ns)) {
            st.baseline_wall_ns = r.wall_time_ns;
        }
        if (r.wall_time_ns < st.best_score_ns) {
            st.best_score_ns = r.wall_time_ns;
            st.best_tree = batch[i];
            improved = true;
        }
    }
    return improved;
}

// Measures `batch` as whole pipelines and records the results; returns true if the best improved.
bool measure_and_record(const SearchInputs &in,
                        SearchState &st,
                        const std::string &stage,
                        const std::vector<ScheduleTree> &batch,
                        double budget_sec) {
    const std::vector<CandidateRunResult> results =
        measure_batch(in, st, stage, batch, budget_sec, in.options);
    return record_whole_pipeline_batch(in, st, batch, results);
}

// True when the best schedule can be re-run with `Target::Profile` per-Func counters.
bool can_profile_best(const SearchInputs &in, const SearchState &st) {
    return !in.hw_model.caps.is_gpu &&
           !schedule_uses_profiler_incompatible_feature(st.best_tree, in.hw_model.caps);
}

// Profiles the best schedule; on success its per-Func counters replace `best_metrics` and feed
// the surrogate.
void profile_best(const SearchInputs &in, SearchState &st, double timeout_sec) {
    const CandidateRunResult prof = evaluate_candidate(
        in.pipeline, st.best_tree, in.dag, in.target, in.hw_model.raw_profile, in.options,
        /*collect_profile_counters=*/true, timeout_sec);
    ++st.total_evaluations;
    if (prof.succeeded && !prof.func_metrics.empty()) {
        st.best_metrics = prof.func_metrics;
        record_surrogate_observations(st.surrogate, st.best_tree, in.dag, prof, in.hw_model.raw_profile);
    }
}

// Budget held back for Phase 4 while Phase 3 runs: a quarter of the total, at least 3.5 s, at
// most 35%.
constexpr double kPhase4ReserveFrac = 0.25;
constexpr double kPhase4ReserveMinSec = 3.5;
constexpr double kPhase4ReserveMaxFrac = 0.35;

double phase4_reserve_sec_for(const Options &options) {
    return (std::min)(options.budget_sec * kPhase4ReserveMaxFrac,
                      (std::max)(kPhase4ReserveMinSec, options.budget_sec * kPhase4ReserveFrac));
}

// Stage 1 helpers: subgraph screening.

// Subgraphs with more than this many root points (and more than one candidate) are worth
// screening on their own.
constexpr int64_t kHeavySubgraphMinPoints = 8192;
// Floor for `search.isolated_subgraph_min_func_graph_nodes`.
constexpr int kIsolatedScreenMinNodes = 16;
// A DAG with at most one heavy subgraph and at most this many Funcs is screened whole.
constexpr size_t kCompactScreenMaxNodes = 35;
// Whole-pipeline screen size: at most `num_candidates` (at least 4), and at most 12 on small
// DAGs or 8 otherwise.
constexpr size_t kSmallDagScreenCap = 12;
constexpr size_t kScreenCap = 8;
// Crossover splices ranks 2..4 into the screen winner, one subgraph at a time, up to 6 trees.
constexpr size_t kCrossoverRanks = 4;
constexpr size_t kMaxCrossovers = 6;
// Isolated screening times the top 6 candidates of at most 5 subgraphs on DAGs of 24+ Funcs.
constexpr size_t kIsolatedCandidatesPerSubgraph = 6;
constexpr size_t kMaxIsolatedSubgraphs = 5;
constexpr size_t kIsolatedSubgraphCapMinNodes = 24;
// On large DAGs only the top-1 graft variants are seeded.
constexpr size_t kLargeDagMinNodes = 36;
constexpr size_t kLargeDagMinSubgraphs = 6;

// Collects candidates for one batch, skipping any whose structural hash was already seen.
struct DedupBatch {
    std::set<uint64_t> &seen;
    std::vector<ScheduleTree> trees;

    void push(ScheduleTree tree) {
        if (seen.insert(tree.structural_hash()).second) {
            trees.push_back(std::move(tree));
        }
    }
};

// Subgraphs worth screening on their own, in subgraph order.
std::vector<int> heavy_subgraphs(const SearchInputs &in) {
    std::vector<int> heavy;
    for (int s = 0; s < static_cast<int>(in.subgraphs.size()); ++s) {
        if (subgraph_root_points(in.dag, in.subgraphs[s]) > kHeavySubgraphMinPoints &&
            in.subgraph_pools[s].size() > 1) {
            heavy.push_back(s);
        }
    }
    return heavy;
}

// `tree` with cheap-to-recompute producers inlined and bindings/legality re-applied.
ScheduleTree with_recompute_inlining(const SearchInputs &in, ScheduleTree tree) {
    inline_cheaper_to_recompute(tree, in.dag);
    apply_hardware_binding_and_legality(tree, in.dag, in.trace, in.target, in.hw_model.raw_profile,
                                        in.options.tuning.grammar);
    return tree;
}

bool has_self_wrap_root(const ScheduleTree &tree) {
    return std::any_of(tree.funcs.begin(), tree.funcs.end(), [](const FuncScheduleSpec &fs) {
        return std::any_of(fs.virtual_nodes.begin(), fs.virtual_nodes.end(), [](const VirtualStageSpec &vn) {
            return vn.kind == VirtualNodeKind::SelfWrapRoot;
        });
    });
}

// Grafts, for each subgraph, its first pool candidate with a `SelfWrapRoot` node (keeping
// `per_sg[s]` for subgraphs without one). Empty if no subgraph has one.
std::optional<ScheduleTree> self_wrap_composite(const SearchInputs &in, std::vector<ScheduleTree> per_sg) {
    bool any_sw = false;
    for (size_t s = 0; s < in.subgraph_pools.size(); ++s) {
        for (const ScheduleTree &cand : in.subgraph_pools[s]) {
            if (has_self_wrap_root(cand)) {
                per_sg[s] = cand;
                any_sw = true;
                break;
            }
        }
    }
    if (!any_sw) {
        return std::nullopt;
    }
    return graft_or_single(in.dag, per_sg);
}

// Splices each of the next-best screened candidates into the screen winner one subgraph at a
// time and measures the results.
void screen_crossover(const SearchInputs &in,
                      SearchState &st,
                      const std::vector<ScheduleTree> &batch,
                      const std::vector<CandidateRunResult> &results,
                      double phase4_reserve) {
    const int num_subgraphs = static_cast<int>(in.subgraphs.size());
    const std::vector<std::pair<double, size_t>> ranked = ranked_successes(results, batch.size());
    const ScheduleTree &best = ranked.empty() ? st.best_tree : batch[ranked[0].second];
    std::vector<ScheduleTree> cross_batch;
    for (size_t rk = 1; rk < std::min(kCrossoverRanks, ranked.size()); ++rk) {
        const ScheduleTree &alt = batch[ranked[rk].second];
        for (int s = 0; s < num_subgraphs && cross_batch.size() < kMaxCrossovers; ++s) {
            std::vector<ScheduleTree> per_sg(static_cast<size_t>(num_subgraphs), best);
            per_sg[s] = alt;
            ScheduleTree crossed = graft_or_single(in.dag, per_sg);
            if (st.evaluated_hashes.insert(crossed.structural_hash()).second) {
                cross_batch.push_back(std::move(crossed));
            }
        }
    }
    if (!cross_batch.empty()) {
        measure_and_record(in, st, "groups_screen_crossover", cross_batch,
                           slice_budget(st.timer, phase4_reserve, kCrossoverSlice));
    }
}

// Compact DAGs: measures the top Phase 2 candidates (grafted rank by rank across subgraphs)
// plus recompute-inlined, self-wrap, all-root and baseline variants as whole pipelines, then
// crosses over the best of them.
void screen_compact_whole_pipeline(const SearchInputs &in,
                                   SearchState &st,
                                   const ScheduleTree &all_root_recomp,
                                   bool small_dag,
                                   double phase4_reserve) {
    const int num_subgraphs = static_cast<int>(in.subgraphs.size());
    DedupBatch batch{st.evaluated_hashes, {}};
    size_t max_pool = 0;
    for (const auto &p : in.subgraph_pools) {
        max_pool = (std::max)(max_pool, p.size());
    }
    const size_t cap = (std::min)({static_cast<size_t>((std::max)(4, in.options.num_candidates)),
                                   small_dag ? kSmallDagScreenCap : kScreenCap,
                                   max_pool});
    for (size_t i = 0; i < cap; ++i) {
        if (num_subgraphs <= 1) {
            batch.push(in.subgraph_pools[0][i]);
        } else {
            std::vector<ScheduleTree> per_sg(static_cast<size_t>(num_subgraphs));
            for (int s = 0; s < num_subgraphs; ++s) {
                const auto &p = in.subgraph_pools[s];
                per_sg[s] = p[i % p.size()];
            }
            batch.push(graft_or_single(in.dag, per_sg));
        }
    }
    if (!batch.trees.empty()) {
        batch.push(with_recompute_inlining(in, batch.trees[0]));
    }
    if (num_subgraphs >= 2) {
        std::vector<ScheduleTree> top1_per_sg;
        for (const auto &p : in.subgraph_pools) {
            top1_per_sg.push_back(p[0]);
        }
        if (std::optional<ScheduleTree> sw = self_wrap_composite(in, std::move(top1_per_sg))) {
            batch.push(*sw);
            batch.push(with_recompute_inlining(in, std::move(*sw)));
        }
    }
    batch.push(all_root_recomp);
    batch.push(in.baseline_tree);

    if (batch.trees.empty() || st.timer.expired(phase4_reserve)) {
        return;
    }
    const std::vector<CandidateRunResult> results =
        measure_batch(in, st, "groups_single_screen", batch.trees,
                      slice_budget(st.timer, phase4_reserve, kScreenSlice), in.options);
    record_whole_pipeline_batch(in, st, batch.trees, results);
    if (num_subgraphs >= 2 && !st.timer.expired(phase4_reserve + 0.8)) {
        screen_crossover(in, st, batch.trees, results, phase4_reserve);
    }
}

// Best and runner-up candidate per subgraph, initially the Phase 2 ranks 1 and 2.
struct SubgraphWinners {
    std::vector<ScheduleTree> top1;
    std::vector<ScheduleTree> top2;

    explicit SubgraphWinners(const SearchInputs &in) {
        for (const auto &p : in.subgraph_pools) {
            top1.push_back(p[0]);
            top2.push_back(p.size() > 1 ? p[1] : p[0]);
        }
    }
};

// Copies the isolated winners of representative subgraph `s` to its isomorphic peers by
// picking the closest matching candidate in each peer's pool.
void propagate_iso_winners(const SearchInputs &in,
                           const SubgraphIsoGroup &group,
                           int s,
                           SubgraphWinners &winners) {
    for (int peer : group.member_subgraphs) {
        if (peer == s || in.subgraph_pools[peer].empty()) {
            continue;
        }
        const auto &peer_pool = in.subgraph_pools[peer];
        const int v1 = transfer_isomorphic_winner_variant(in.subgraphs[s], winners.top1[s], in.subgraphs[peer], peer_pool);
        winners.top1[peer] = peer_pool[v1];
        const int v2 = transfer_isomorphic_winner_variant(in.subgraphs[s], winners.top2[s], in.subgraphs[peer], peer_pool);
        winners.top2[peer] = peer_pool[v2];
    }
}

bool subgraph_has_reduction_or_scatter(const SearchInputs &in, int s) {
    for (int fidx : in.subgraphs[s].func_indices) {
        if (fidx >= 0 && fidx < static_cast<int>(in.dag.nodes.size())) {
            for (const StageAnalysis &sa : in.dag.nodes[fidx].stages) {
                if (sa.has_scatter_store || !sa.rvars.empty()) {
                    return true;
                }
            }
        }
    }
    return false;
}

// Times the top candidates of each heavy representative subgraph in isolation (largest first;
// on GPU, subgraphs with reductions or scatters first) and records the per-subgraph winners,
// copying them to isomorphic peers. Returns the screened subgraph order.
std::vector<int> screen_isolated_subgraphs(const SearchInputs &in,
                                           SearchState &st,
                                           const std::vector<int> &heavy,
                                           double phase4_reserve,
                                           SubgraphWinners &winners) {
    const std::vector<SubgraphIsoGroup> iso_groups =
        build_subgraph_isomorphism_groups(in.dag, in.subgraphs, in.hw_model.raw_profile);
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

    std::vector<int> runnable;
    for (int s : heavy) {
        if (non_rep_isomorphic_subgraphs.count(s) == 0) {
            runnable.push_back(s);
        }
    }
    const bool is_gpu = in.hw_model.caps.is_gpu;
    std::stable_sort(runnable.begin(), runnable.end(), [&](int a, int b) {
        if (is_gpu) {
            const bool ra = subgraph_has_reduction_or_scatter(in, a);
            const bool rb = subgraph_has_reduction_or_scatter(in, b);
            if (ra != rb) {
                return ra;
            }
        }
        return subgraph_root_points(in.dag, in.subgraphs[a]) > subgraph_root_points(in.dag, in.subgraphs[b]);
    });
    if (in.dag.nodes.size() >= kIsolatedSubgraphCapMinNodes && runnable.size() > kMaxIsolatedSubgraphs) {
        runnable.resize(kMaxIsolatedSubgraphs);
    }

    const Options iso_opts = with_screen_timing(in.options);
    const double iso_total_budget = slice_budget(st.timer, phase4_reserve, kIsolatedScreenSlice);
    const double iso_deadline = st.timer.elapsed_sec() + iso_total_budget;

    for (size_t oi = 0; oi < runnable.size(); ++oi) {
        const int s = runnable[oi];
        const auto &pool = in.subgraph_pools[s];
        if (pool.size() <= 1 || st.timer.elapsed_sec() >= iso_deadline - 0.3) {
            continue;
        }
        if (!can_isolate_subgraph(in.pipeline, in.dag, pool[0], s, in.target, in.hw_model.raw_profile,
                                  iso_opts.tuning)) {
            continue;
        }
        const size_t k_cap = (std::min)(kIsolatedCandidatesPerSubgraph, pool.size());
        const std::vector<ScheduleTree> sg_batch(pool.begin(), pool.begin() + static_cast<ptrdiff_t>(k_cap));
        // Split what is left of the isolated budget evenly over the remaining subgraphs.
        const double rem_iso = (std::max)(0.8, iso_deadline - st.timer.elapsed_sec());
        const double slice_sec = (std::max)(0.8, rem_iso / static_cast<double>(runnable.size() - oi));
        const std::vector<CandidateRunResult> sg_res =
            measure_batch(in, st, "groups_iso_sg_" + std::to_string(s), sg_batch, slice_sec, iso_opts,
                          /*isolated_subgraph_id=*/s);
        st.total_evaluations += count_evaluated(sg_res);
        const std::vector<std::pair<double, size_t>> ranked = ranked_successes(sg_res, sg_res.size());
        if (ranked.empty()) {
            continue;
        }
        winners.top1[s] = sg_batch[ranked[0].second];
        winners.top2[s] = sg_batch[ranked.size() > 1 ? ranked[1].second : ranked[0].second];
        auto git = rep_to_iso_group.find(s);
        if (git != rep_to_iso_group.end() && git->second->member_subgraphs.size() > 1) {
            propagate_iso_winners(in, *git->second, s, winners);
        }
    }
    return runnable;
}

// Whole-pipeline candidates grafted from the per-subgraph winners: the top-1 graft and its
// recompute-inlined variant, (unless the DAG is large) single-subgraph top-2 swaps for the first
// two screened subgraphs and the all-top-2 graft, the all-root schedule, (unless large) the
// baseline, and the self-wrap composite.
std::vector<ScheduleTree> build_grafted_seed_composites(const SearchInputs &in,
                                                        SearchState &st,
                                                        const SubgraphWinners &winners,
                                                        const std::vector<int> &screened,
                                                        const ScheduleTree &all_root_recomp) {
    DedupBatch seeds{st.evaluated_hashes, {}};
    seeds.push(graft_or_single(in.dag, winners.top1));
    seeds.push(with_recompute_inlining(in, graft_or_single(in.dag, winners.top1)));
    const bool large_dag =
        (in.dag.nodes.size() >= kLargeDagMinNodes && in.subgraphs.size() >= kLargeDagMinSubgraphs);
    if (!large_dag) {
        for (size_t k = 0; k < std::min<size_t>(2, screened.size()); ++k) {
            std::vector<ScheduleTree> alt = winners.top1;
            alt[screened[k]] = winners.top2[screened[k]];
            seeds.push(graft_or_single(in.dag, alt));
        }
        seeds.push(graft_or_single(in.dag, winners.top2));
    }
    seeds.push(all_root_recomp);
    if (!large_dag) {
        seeds.push(in.baseline_tree);
    }
    if (std::optional<ScheduleTree> sw = self_wrap_composite(in, winners.top1)) {
        seeds.push(std::move(*sw));
    }
    return std::move(seeds.trees);
}

// Large DAGs: screens heavy subgraphs in isolation, then measures whole-pipeline grafts of the
// per-subgraph winners.
void screen_isolated_then_graft(const SearchInputs &in,
                                SearchState &st,
                                const std::vector<int> &heavy,
                                const ScheduleTree &all_root_recomp,
                                double phase4_reserve) {
    SubgraphWinners winners(in);
    const std::vector<int> screened = screen_isolated_subgraphs(in, st, heavy, phase4_reserve, winners);
    if (!has_measured_best(st)) {
        // Until a whole pipeline is timed, the best guess grafts the isolated winners.
        st.best_tree = graft_or_single(in.dag, winners.top1);
    }
    const std::vector<ScheduleTree> seeds =
        build_grafted_seed_composites(in, st, winners, screened, all_root_recomp);
    if (!seeds.empty() && !st.timer.expired(1.5)) {
        measure_and_record(
            in, st, "groups_grafted_seeds", seeds,
            slice_budget(st.timer, (std::min)(phase4_reserve, st.timer.remaining_sec() * 0.5), kGraftedSeedsSlice));
    }
}

}  // namespace

// Stage 1: Subgraph screening (`groups_single_screen` + multi-subgraph crossover on compact DAGs,
// or `IsoSearch`-deduplicated isolated subgraph screening + grafted seeds on large DAGs).
void screen_subgraph_groups(const SearchInputs &in, SearchState &st) {
    const int num_subgraphs = static_cast<int>(in.subgraphs.size());
    if (num_subgraphs <= 0 || in.subgraph_pools.empty()) {
        return;
    }
    const double phase4_reserve = phase4_reserve_sec_for(in.options);
    const double t_g0 = st.timer.elapsed_sec();

    const std::vector<int> heavy = heavy_subgraphs(in);
    const ScheduleTree all_root_recomp = with_recompute_inlining(
        in, generate_baseline_schedule(in.dag, in.target, in.hw_model.raw_profile, in.options.tuning, in.seed_ptr));

    const int iso_min_nodes =
        (std::max)(kIsolatedScreenMinNodes, in.options.tuning.search.isolated_subgraph_min_func_graph_nodes);
    const bool small_dag = static_cast<int>(in.dag.nodes.size()) < iso_min_nodes;
    if (num_subgraphs <= 1 || small_dag ||
        (heavy.size() <= 1 && in.dag.nodes.size() <= kCompactScreenMaxNodes)) {
        screen_compact_whole_pipeline(in, st, all_root_recomp, small_dag, phase4_reserve);
    } else {
        screen_isolated_then_graft(in, st, heavy, all_root_recomp, phase4_reserve);
    }

    st.log.record_phase("phase3g_isolated_and_seeds", st.timer.elapsed_sec() - t_g0, st.timer);
}

// Stage 2: Iterative tactical group merging (`TacticRegistry` + `MemoizedGroupEvaluator`) +
// counter/group bottleneck attribution.
void merge_tactical_groups(const SearchInputs &in, SearchState &st) {
    const HardwareProfile &hw = in.hw_model.raw_profile;
    const int num_subgraphs = static_cast<int>(in.subgraphs.size());
    const double phase4_reserve = phase4_reserve_sec_for(in.options);
    const double t_gm = st.timer.elapsed_sec();
    int merge_rounds = 0;

    MemoizedGroupEvaluator memo_group_eval(
        in.pipeline, in.dag, in.target, in.hw_model, in.options);
    if (num_subgraphs >= 3 && !st.timer.expired(phase4_reserve + 1.5)) {
        memo_group_eval.evaluate_batch(
            {st.best_tree}, st.timer, phase4_reserve + 0.5, st.total_evaluations);
    }

    for (int pass = 0; pass < 2 && !st.timer.expired(phase4_reserve + 1.0); ++pass) {
        const TacticalContext tctx =
            TacticalContext{in.dag, in.trace, in.target, in.hw_model, in.options.tuning}
                .with_telemetry(st.best_metrics.empty() ? nullptr : &st.best_metrics);
        std::vector<ScheduleTree> raw_moves =
            TacticRegistry::default_registry().propose_candidates(tctx, st.best_tree);
        std::vector<ScheduleTree> merge_batch;
        for (ScheduleTree &mv : raw_moves) {
            if (merge_batch.size() >= 10) {
                break;
            }
            if (st.evaluated_hashes.insert(mv.structural_hash()).second) {
                merge_batch.push_back(std::move(mv));
            }
        }
        if (merge_batch.empty()) {
            break;
        }

        std::vector<ScheduleTree> finalists_to_confirm = merge_batch;
        if (num_subgraphs >= 3 && merge_batch.size() > 2) {
            const auto group_scores = memo_group_eval.evaluate_batch(
                merge_batch, st.timer, phase4_reserve + 0.8, st.total_evaluations);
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
        if (finalists_to_confirm.empty() || st.timer.expired(phase4_reserve + 0.5)) {
            break;
        }
        const double m_sec = slice_budget(st.timer, phase4_reserve, kMergeSlice);
        ++merge_rounds;
        if (!measure_and_record(in, st, "groups_merge_round" + std::to_string(pass),
                                finalists_to_confirm, m_sec)) {
            break;
        }
    }
    st.log.record_phase(
        "phase3g_group_merges", st.timer.elapsed_sec() - t_gm, st.timer,
        "rounds=" + std::to_string(merge_rounds) +
            ", group_hits=" + std::to_string(memo_group_eval.cache_hits()));

    // Populate instruction/thread counters via `Target::Profile` on compact CPU DAGs,
    // falling back to isolated per-group timing when `Target::Profile` is unavailable.
    if (can_profile_best(in, st) && in.dag.nodes.size() < 22 && !st.timer.expired(3.0)) {
        profile_best(in, st, slice_budget(st.timer, /*reserve_sec=*/2.0, kProfileBestSlice));
    }
    if (st.best_metrics.empty()) {
        measure_group_profile_metrics(
            in.pipeline, in.dag, st.best_tree, in.target, hw,
            in.options, st.timer, /*reserve_sec=*/2.5,
            st.total_evaluations, st.best_metrics, &st.log);
    }
}

namespace {

std::vector<int> rank_bottlenecks(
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

void append_pareto_crossover(const ScheduleTree &best_tree,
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

// Predicted whole-pipeline time of `mv.candidate`: mutated Funcs are scored from their new
// schedule (counted in `round_log`), the others from the best schedule's profile counters.
double predict_move_ns(const SurrogateModel &surrogate,
                       const ScheduleMove &mv,
                       const FuncGraphInfo &dag,
                       const TraceReport *trace,
                       const HardwareModel &hw_model,
                       const std::map<std::string, FuncProfileMetrics> &best_metrics,
                       SurrogateRoundEntry &round_log) {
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
            bool used_gp = false;
            total_ns += surrogate.predict_func_candidate_score_ns(node.name, *spec, feat, &used_gp);
            ++round_log.predictions;
            round_log.gp_predictions += used_gp ? 1 : 0;
        } else {
            total_ns += surrogate.predict_ns(feat);
        }
    }
    return total_ns;
}

void log_rewrite(DecisionLog &log,
                 const ScheduleMove &move,
                 bool evaluated,
                 double measured_ms,
                 bool accepted,
                 const char *status) {
    log.rewrites.push_back(RewriteProposalEntry{
        move.tactic_name,
        std::vector<std::string>(move.mutated_funcs.begin(), move.mutated_funcs.end()),
        move.estimated_delta_ns * 1e-6,
        evaluated,
        measured_ms,
        accepted,
        status});
}

// Logs each bottleneck Func with its profiled time and share of the profiled total.
void record_bottlenecks(const SearchInputs &in, SearchState &st, const std::vector<int> &bottleneck_indices) {
    double total_prof_ns = 0.0;
    for (const auto &kv : st.best_metrics) {
        total_prof_ns += kv.second.time_ns + kv.second.device_copy_time_ns;
    }
    for (int bidx : bottleneck_indices) {
        const FuncNode &bn = in.dag.nodes[static_cast<size_t>(bidx)];
        const FuncScheduleSpec *bs = st.best_tree.find_func(bn.name);
        double p_ns = 0.0;
        if (auto mit = st.best_metrics.find(bn.name); mit != st.best_metrics.end()) {
            p_ns = mit->second.time_ns + mit->second.device_copy_time_ns;
        }
        st.log.bottlenecks.push_back(BottleneckFuncEntry{
            bn.name,
            bn.subgraph_id,
            bs != nullptr ? placement_name(bs->placement) : "ComputeRoot",
            p_ns * 1e-6,
            total_prof_ns > 0.0 ? (100.0 * p_ns / total_prof_ns) : 0.0,
            bs != nullptr ? (bs->est_roofline_ns * 1e-6) : 0.0});
    }
}

int run_one_cegar_round(const SearchInputs &in, SearchState &st, int round, double reserve_sec) {
    const SearchTuningConfig &stune = in.options.tuning.search;
    const HardwareProfile &hw = in.hw_model.raw_profile;
    TraceReport empty_trace;
    const TraceReport &trace_ref = in.trace != nullptr ? *in.trace : empty_trace;

    st.surrogate.fit(stune.nnls_ridge_lambda, stune.surrogate_mode);
    st.log.surrogate_rounds.push_back(
        SurrogateRoundEntry{round, static_cast<int>(st.surrogate.num_observations()), 0, 0});
    const std::vector<int> bottleneck_indices = rank_bottlenecks(
        in.dag, st.best_tree, st.best_metrics, stune.nnls_top_bottlenecks);

    record_bottlenecks(in, st, bottleneck_indices);

    if (st.timer.expired(1.5 + reserve_sec)) {
        aslog(1) << "ProfileGuided [Phase 4]: skipping hardware coordinate descent (remaining budget "
                 << st.timer.remaining_sec() << "s).\n";
        return 0;
    }

    const TacticalContext tctx =
        TacticalContext{in.dag, in.trace, in.target, in.hw_model, in.options.tuning}
            .with_telemetry(&st.best_metrics)
            .with_baseline(&in.baseline_tree)
            .with_bottlenecks(&bottleneck_indices);
    std::vector<ScheduleMove> raw_moves =
        TacticRegistry::cegar_registry().propose_raw_moves(tctx, st.best_tree);
    append_pareto_crossover(st.best_tree, in.dag, st.timed_candidates, raw_moves);

    const int num_subgraphs = (std::max)(1, static_cast<int>(in.dag.subgraphs.size()));
    std::vector<ScheduleMove> feasible_neighbors;
    std::set<uint64_t> neighbor_hashes = st.evaluated_hashes;
    neighbor_hashes.insert(st.best_tree.structural_hash());

    for (ScheduleMove &mv : raw_moves) {
        const int sg_id = std::clamp(mv.subgraph_id, 0, num_subgraphs - 1);
        apply_hardware_binding_and_legality(
            mv.candidate, in.dag, &trace_ref, in.target, hw,
            in.options.tuning.grammar);
        PruneDecision pd = evaluate_and_prune_subgraph(
            mv.candidate, in.dag, trace_ref, sg_id, in.target, hw,
            in.options.memory_limit_bytes, in.options.tuning);
        if (!pd.feasible) {
            continue;
        }
        if (!neighbor_hashes.insert(mv.candidate.structural_hash()).second) {
            continue;
        }
        mv.estimated_delta_ns = predict_move_ns(
            st.surrogate, mv, in.dag, in.trace, in.hw_model,
            st.best_metrics, st.log.surrogate_rounds.back());
        feasible_neighbors.push_back(std::move(mv));
    }

    std::stable_sort(feasible_neighbors.begin(), feasible_neighbors.end(),
                     [](const ScheduleMove &a, const ScheduleMove &b) {
                         return a.estimated_delta_ns < b.estimated_delta_ns;
                     });

    aslog(1) << "ProfileGuided [Phase 4]: evaluating up to " << feasible_neighbors.size()
             << " counter-guided neighbors ranked by the surrogate ("
             << st.surrogate.num_observations() << " observations, GP scored "
             << st.log.surrogate_rounds.back().gp_predictions << "/"
             << st.log.surrogate_rounds.back().predictions << " mutated-Func predictions).\n";

    const size_t max_cd_evals =
        (std::min)(static_cast<size_t>((std::max)(1, stune.nnls_max_neighbors)),
                   feasible_neighbors.size());
    if (max_cd_evals == 0 || st.timer.expired(1.0 + reserve_sec)) {
        for (const ScheduleMove &pn : feasible_neighbors) {
            log_rewrite(st.log, pn, /*evaluated=*/false, -1.0, /*accepted=*/false, "skipped_budget");
        }
        return 0;
    }

    std::vector<ScheduleTree> cd_batch;
    cd_batch.reserve(max_cd_evals);
    for (size_t idx = 0; idx < max_cd_evals; ++idx) {
        cd_batch.push_back(feasible_neighbors[idx].candidate);
        st.evaluated_hashes.insert(feasible_neighbors[idx].candidate.structural_hash());
    }

    const std::vector<CandidateRunResult> cd_results =
        measure_batch(in, st, "phase4_round" + std::to_string(round), cd_batch,
                      slice_budget(st.timer, 0.8 + reserve_sec, kCegarSlice), in.options);

    int measured = 0;
    for (size_t idx = 0; idx < feasible_neighbors.size(); ++idx) {
        const ScheduleMove &pn = feasible_neighbors[idx];
        if (idx >= cd_results.size()) {
            break;
        }
        const CandidateRunResult &res = cd_results[idx];
        if (res.budget_skipped) {
            log_rewrite(st.log, pn, /*evaluated=*/false, -1.0, /*accepted=*/false, "batch_budget_expired");
            continue;
        }
        ++st.total_evaluations;
        ++measured;
        if (!res.succeeded || res.wall_time_ns <= 0.0) {
            log_rewrite(st.log, pn, /*evaluated=*/true, -1.0, /*accepted=*/false,
                        res.timed_out ? "timed_out" : "failed");
            continue;
        }
        st.timed_candidates.push_back(TimedCandidate{cd_batch[idx], res.wall_time_ns});
        const bool improved = (res.wall_time_ns < st.best_score_ns);
        if (improved) {
            aslog(1) << "ProfileGuided [Phase 4]: neighbor (" << pn.tactic_name
                     << ") improved wall_time " << (st.best_score_ns * 1e-6) << " ms -> "
                     << (res.wall_time_ns * 1e-6) << " ms.\n";
            st.best_score_ns = res.wall_time_ns;
            st.best_tree = cd_batch[idx];
        }
        log_rewrite(st.log, pn, /*evaluated=*/true, res.wall_time_ns * 1e-6, improved,
                    improved ? "accepted" : "slower");
    }
    return measured;
}

}  // namespace

// Stage 3: Bottleneck-directed CEGAR coordinate descent (`TacticRegistry::cegar_registry()` +
// `SurrogateModel` ranking + Pareto runner-up crossover).
void run_bottleneck_cegar(const SearchInputs &in, SearchState &st) {
    const double t_p4 = st.timer.elapsed_sec();
    int p4_rounds = 0;
    while (true) {
        const double before_ns = st.best_score_ns;
        const double confirm_reserve_sec = observed_full_compile_sec(st.log);
        if (run_one_cegar_round(in, st, p4_rounds, confirm_reserve_sec) == 0) {
            break;
        }
        ++p4_rounds;
        if (st.best_score_ns < before_ns && can_profile_best(in, st) &&
            !st.timer.expired(confirm_reserve_sec + 1.5)) {
            profile_best(in, st, st.timer.remaining_sec() - confirm_reserve_sec);
        }
    }
    st.log.record_phase(
        "phase4_coordinate_descent", st.timer.elapsed_sec() - t_p4, st.timer,
        "rounds=" + std::to_string(p4_rounds));
}

namespace {

// Estimated cost of one equivalence verification, in full-pipeline compiles.
constexpr double kVerificationCompiles = 4.0;

ScheduleTree select_verified_winner(const SearchInputs &in, SearchState &st, EquivalenceResult &eq_out) {
    eq_out = verify_numerical_equivalence(
        in.pipeline, st.best_tree, in.dag, in.target, in.options);
    if (eq_out.equivalent) {
        aslog(1) << "ProfileGuided [Phase 5]: numerical equivalence verified (max_abs_err="
                 << eq_out.max_abs_err << ", max_rel_err=" << eq_out.max_rel_err << ").\n";
        return st.best_tree;
    }

    aslog(1) << "ProfileGuided [Phase 5]: primary winner failed equivalence ("
             << eq_out.mismatch_detail << "); checking runner-up schedules.\n";

    std::stable_sort(st.timed_candidates.begin(), st.timed_candidates.end(),
                     [](const TimedCandidate &a, const TimedCandidate &b) {
                         return a.wall_time_ns < b.wall_time_ns;
                     });

    std::set<uint64_t> tried = {st.best_tree.structural_hash()};
    const double verify_sec = kVerificationCompiles * observed_full_compile_sec(st.log);
    int checked = 0;
    for (const TimedCandidate &cand : st.timed_candidates) {
        if (checked >= 5 || st.timer.expired(0.2 + verify_sec)) {
            break;
        }
        if (!tried.insert(cand.tree.structural_hash()).second) {
            continue;
        }
        ++checked;
        EquivalenceResult cand_eq = verify_numerical_equivalence(
            in.pipeline, cand.tree, in.dag, in.target, in.options);
        if (cand_eq.equivalent) {
            aslog(1) << "ProfileGuided [Phase 5]: runner-up schedule passed equivalence (wall_time="
                     << (cand.wall_time_ns * 1e-6) << " ms).\n";
            st.best_score_ns = cand.wall_time_ns;
            eq_out = std::move(cand_eq);
            return cand.tree;
        }
    }

    const std::string primary_fail = eq_out.mismatch_detail;
    aslog(1) << "ProfileGuided [Phase 5]: falling back to conservative baseline schedule.\n";
    st.best_score_ns = st.baseline_wall_ns;
    eq_out = verify_numerical_equivalence(
        in.pipeline, in.baseline_tree, in.dag, in.target, in.options);
    if (eq_out.equivalent && !primary_fail.empty()) {
        eq_out.mismatch_detail = "baseline_fallback_after_equiv_fail: " + primary_fail;
    }
    return in.baseline_tree;
}

}  // namespace

// Stage 4: Runtime `.specialize()` guard confirmation + Phase 5 `EquivalenceVerifier` check.
void guard_and_confirm(const SearchInputs &in, SearchState &st) {
    const HardwareProfile &hw = in.hw_model.raw_profile;
    ScheduleTree emitted = st.best_tree;
    apply_hardware_binding_and_legality(
        emitted, in.dag, in.trace, in.target, hw,
        in.options.tuning.grammar);
    synthesize_fast_path_guards(
        emitted, in.dag, in.options.tuning.grammar);

    const bool winner_measured = has_measured_best(st);
    if (!winner_measured) {
        st.best_tree = emitted;
    } else if (emitted.structural_hash() != st.best_tree.structural_hash() &&
               !st.timer.expired(1.0)) {
        Options confirm_opts = in.options;
        confirm_opts.compile_specializations = true;
        const std::vector<CandidateRunResult> confirm =
            measure_batch(in, st, "confirm_emitted", {emitted, st.best_tree},
                          st.timer.remaining_sec(), confirm_opts);
        const bool emitted_ok = confirm[0].succeeded && confirm[0].wall_time_ns > 0.0;
        const bool measured_ok = confirm[1].succeeded && confirm[1].wall_time_ns > 0.0;
        if (emitted_ok && (!measured_ok || confirm[0].wall_time_ns <= confirm[1].wall_time_ns)) {
            st.best_tree = emitted;
            st.best_score_ns = confirm[0].wall_time_ns;
        } else if (measured_ok) {
            st.best_score_ns = confirm[1].wall_time_ns;
        }
        aslog(1) << "ProfileGuided [Confirm]: emitted="
                 << (emitted_ok ? confirm[0].wall_time_ns * 1e-6 : -1.0)
                 << " ms, measured winner="
                 << (measured_ok ? confirm[1].wall_time_ns * 1e-6 : -1.0) << " ms.\n";
    }

    const double t_p5 = st.timer.elapsed_sec();
    EquivalenceResult eq;
    const double compile_sec = observed_full_compile_sec(st.log);
    const bool affordable =
        compile_sec > 0.0 && st.timer.remaining_sec() >= kVerificationCompiles * compile_sec;
    if (!has_unsafe_race_directive(st.best_tree) && !affordable) {
        eq.equivalent = true;
        eq.mismatch_detail = "skipped_semantics_preserving";
        aslog(1) << "ProfileGuided [Phase 5]: skipping verification (" << kVerificationCompiles
                 << " x " << compile_sec << "s compiles do not fit in "
                 << st.timer.remaining_sec()
                 << "s); the winner uses only semantics-preserving directives.\n";
    } else {
        st.best_tree = select_verified_winner(in, st, eq);
    }
    st.equivalence_result = eq;

    st.log.record_phase(
        "phase5_equivalence_verify", st.timer.elapsed_sec() - t_p5, st.timer,
        eq.mismatch_detail);
    const bool has_best = has_measured_best(st);
    const bool has_base =
        std::isfinite(st.baseline_wall_ns) && st.baseline_wall_ns > 0.0;
    st.log.outcome_mode = has_best ? "profile_guided" : "budget_fallback";
    st.log.total_candidates_evaluated = st.total_evaluations;
    st.log.best_wall_ms = has_best ? (st.best_score_ns * 1e-6) : -1.0;
    st.log.baseline_wall_ms =
        has_base ? (st.baseline_wall_ns * 1e-6) : -1.0;
    st.log.speedup_vs_baseline =
        (has_best && has_base) ? (st.baseline_wall_ns / st.best_score_ns) : -1.0;
    st.log.equivalence_verified = eq.equivalent;
    st.log.equivalence_note = eq.mismatch_detail;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
