#include "tactics/BeamSearch.h"

#include "schedule/Simulation.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

std::vector<ScheduleMove> expand_tactical_beam(const TacticalContext &ctx,
                                               const std::vector<ScheduleTree> &seeds,
                                               const TacticRegistry &registry,
                                               const TacticalBeamConfig &cfg) {
    if (seeds.empty() || cfg.max_depth <= 0 || cfg.beam_width <= 0 || cfg.max_expansions <= 0) {
        return {};
    }

    struct BeamNode {
        ScheduleTree tree;
        std::string chain_name;
        std::string target_func;
        int subgraph_id = 0;
        int depth = 0;
        std::set<std::string> mutated_funcs;
        std::string rationale;
        uint32_t domains_mask = 0;
        double objective_ns = std::numeric_limits<double>::infinity();
        double min_move_priority = 0.0;
    };

    std::unordered_set<uint64_t> seen;
    std::vector<BeamNode> frontier;
    frontier.reserve(seeds.size());
    for (const ScheduleTree &seed : seeds) {
        seen.insert(seed.structural_hash());
        BeamNode n;
        n.tree = seed;
        n.objective_ns = estimate_schedule_objective_ns(
            ctx.dag, ctx.trace, seed, ctx.hw_model, cfg.subgraph_id);
        frontier.push_back(std::move(n));
    }

    std::vector<BeamNode> collected;
    int expansions = 0;

    for (int depth = 0; depth < cfg.max_depth && !frontier.empty() && expansions < cfg.max_expansions; ++depth) {
        // Reserve a configurable share (`depth0_share`) for depth 0 so all canonical seeds get
        // primary tactics while preserving budget for depth-2+ multi-step tactic chaining (e.g.
        // `SubgraphFusionLattice + DoubleStageRegister` or `BlockRegisterAccumulator + AsyncSharedCopy`).
        const int remaining_depths = cfg.max_depth - depth;
        const int remaining_budget = cfg.max_expansions - expansions;
        const int depth_budget =
            (remaining_depths <= 1) ?
                remaining_budget :
            (depth == 0) ?
                (std::max)(1, static_cast<int>(std::lround(remaining_budget * std::clamp(cfg.depth0_share, 0.1, 1.0)))) :
                (std::max)(1, remaining_budget / remaining_depths);
        const int depth_limit = expansions + (std::min)(remaining_budget, depth_budget);

        // Propose moves for every parent in `frontier` and interleave round-robin across parents
        // so early seeds cannot starve later canonical seeds (e.g. smaller GPU blocks or 2D tiles)
        // when `depth_limit` is reached.
        std::vector<std::vector<ScheduleMove>> per_parent_moves;
        per_parent_moves.reserve(frontier.size());
        size_t max_len = 0;
        for (const BeamNode &parent : frontier) {
            std::vector<ScheduleMove> moves =
                registry.propose_moves(ctx, parent.tree, cfg.trigger_mask);
            // Interleave moves round-robin by `tactic_name` within each parent so a single
            // high-fanout tactic (e.g. `GroupMerge` on a 22-stage graph) cannot exhaust
            // `depth_limit` before other registered tactics are evaluated.
            std::vector<std::string> t_order;
            std::unordered_map<std::string, std::vector<size_t>> t_groups;
            for (size_t i = 0; i < moves.size(); ++i) {
                auto &g = t_groups[moves[i].tactic_name];
                if (g.empty()) {
                    t_order.push_back(moves[i].tactic_name);
                }
                g.push_back(i);
            }
            std::vector<ScheduleMove> fair_moves;
            fair_moves.reserve(moves.size());
            size_t round = 0;
            while (fair_moves.size() < moves.size()) {
                for (const std::string &tk : t_order) {
                    const auto &g = t_groups[tk];
                    if (round < g.size()) {
                        fair_moves.push_back(std::move(moves[g[round]]));
                    }
                }
                ++round;
            }
            max_len = (std::max)(max_len, fair_moves.size());
            per_parent_moves.push_back(std::move(fair_moves));
        }

        std::vector<BeamNode> next_level;
        for (size_t mi = 0; mi < max_len && expansions < depth_limit; ++mi) {
            for (size_t pi = 0; pi < frontier.size() && expansions < depth_limit; ++pi) {
                if (mi >= per_parent_moves[pi].size()) {
                    continue;
                }
                const BeamNode &parent = frontier[pi];
                ScheduleMove &mv = per_parent_moves[pi][mi];
                const uint64_t h = mv.candidate.structural_hash();
                if (!seen.insert(h).second) {
                    continue;
                }
                ++expansions;
                const double obj_ns = estimate_schedule_objective_ns(
                    ctx.dag, ctx.trace, mv.candidate, ctx.hw_model, cfg.subgraph_id);
                if (!std::isfinite(obj_ns)) {
                    continue;
                }

                BeamNode child;
                child.tree = std::move(mv.candidate);
                child.chain_name = parent.chain_name.empty() ?
                                       mv.tactic_name :
                                       (parent.chain_name + "+" + mv.tactic_name);
                child.target_func = mv.target_func;
                child.subgraph_id = mv.subgraph_id;
                child.depth = depth + 1;
                child.mutated_funcs = parent.mutated_funcs;
                child.mutated_funcs.insert(mv.mutated_funcs.begin(), mv.mutated_funcs.end());
                child.rationale = mv.rationale;
                child.domains_mask = parent.domains_mask | mv.domains_mask;
                child.objective_ns = obj_ns;
                child.min_move_priority = std::min(parent.min_move_priority, mv.estimated_delta_ns);
                next_level.push_back(std::move(child));
            }
        }

        if (next_level.empty()) {
            break;
        }
        // Interleave round-robin across tactic archetypes (`chain_name`), ordered by `objective_ns`
        // within each archetype, so one high-fanout tactic cannot crowd out distinct strategies.
        auto interleave_by_archetype = [](std::vector<BeamNode> &nodes) {
            std::stable_sort(nodes.begin(), nodes.end(),
                             [](const BeamNode &a, const BeamNode &b) {
                                 return a.objective_ns < b.objective_ns;
                             });
            std::vector<std::string> order;
            std::unordered_map<std::string, std::vector<size_t>> groups;
            for (size_t i = 0; i < nodes.size(); ++i) {
                auto &g = groups[nodes[i].chain_name];
                if (g.empty()) {
                    order.push_back(nodes[i].chain_name);
                }
                g.push_back(i);
            }
            std::vector<BeamNode> interleaved;
            interleaved.reserve(nodes.size());
            size_t round = 0;
            while (interleaved.size() < nodes.size()) {
                for (const std::string &key : order) {
                    const auto &g = groups[key];
                    if (round < g.size()) {
                        interleaved.push_back(std::move(nodes[g[round]]));
                    }
                }
                ++round;
            }
            nodes = std::move(interleaved);
        };

        interleave_by_archetype(next_level);
        for (const BeamNode &bn : next_level) {
            collected.push_back(bn);
        }
        if (static_cast<int>(next_level.size()) > cfg.beam_width) {
            next_level.resize(static_cast<size_t>(cfg.beam_width));
        }
        frontier = std::move(next_level);
    }

    // Emit collected moves in depth-stratified archetype-diverse order:
    //   1. Depth-1 primary tactics (round-robin across `chain_name`, up to 6 per tactic)
    //   2. Depth-2+ composed chains (round-robin across `chain_name`, up to 2 per chain)
    //   3. Any remaining candidates by `objective_ns`.
    {
        std::stable_sort(collected.begin(), collected.end(),
                         [](const BeamNode &a, const BeamNode &b) {
                             if (a.depth != b.depth) {
                                 return a.depth < b.depth;
                             }
                             return a.objective_ns < b.objective_ns;
                         });
        std::vector<std::string> d1_order;
        std::unordered_map<std::string, std::vector<size_t>> d1_groups;
        std::vector<std::string> d2_order;
        std::unordered_map<std::string, std::vector<size_t>> d2_groups;
        for (size_t i = 0; i < collected.size(); ++i) {
            if (collected[i].depth <= 1) {
                auto &g = d1_groups[collected[i].chain_name];
                if (g.empty()) d1_order.push_back(collected[i].chain_name);
                g.push_back(i);
            } else {
                auto &g = d2_groups[collected[i].chain_name];
                if (g.empty()) d2_order.push_back(collected[i].chain_name);
                g.push_back(i);
            }
        }
        std::vector<bool> taken(collected.size(), false);
        std::vector<BeamNode> ordered;
        ordered.reserve(collected.size());
        auto drain_rounds = [&](const std::vector<std::string> &order,
                                const std::unordered_map<std::string, std::vector<size_t>> &groups,
                                size_t max_rounds) {
            for (size_t r = 0; r < max_rounds; ++r) {
                bool any = false;
                for (const std::string &key : order) {
                    const auto &g = groups.at(key);
                    if (r < g.size() && !taken[g[r]]) {
                        taken[g[r]] = true;
                        ordered.push_back(std::move(collected[g[r]]));
                        any = true;
                    }
                }
                if (!any) {
                    break;
                }
            }
        };
        drain_rounds(d1_order, d1_groups, static_cast<size_t>((std::max)(1, cfg.depth1_rounds_per_tactic)));
        drain_rounds(d2_order, d2_groups, static_cast<size_t>((std::max)(1, cfg.depth2_rounds_per_tactic)));
        for (size_t i = 0; i < collected.size(); ++i) {
            if (!taken[i]) {
                ordered.push_back(std::move(collected[i]));
            }
        }
        collected = std::move(ordered);
    }

    std::vector<ScheduleMove> out;
    out.reserve(collected.size());
    for (BeamNode &bn : collected) {
        out.push_back(ScheduleMove{std::move(bn.chain_name), std::move(bn.target_func),
                                   std::move(bn.tree), bn.min_move_priority, bn.subgraph_id,
                                   std::move(bn.mutated_funcs), std::move(bn.rationale),
                                   bn.domains_mask});
    }
    return out;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
