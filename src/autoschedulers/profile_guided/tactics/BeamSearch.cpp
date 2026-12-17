#include "tactics/BeamSearch.h"

#include "schedule/Simulation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

struct BeamNode {
    ScheduleTree tree;
    std::string chain_name;
    std::string target_func;
    int subgraph_id = 0;
    int depth = 0;
    DecisionStage stage = DecisionStage::Topology;
    std::set<std::string> mutated_funcs;
    std::string rationale;
    uint32_t domains_mask = 0;
    double objective_ns = std::numeric_limits<double>::infinity();
    double seed_objective_ns = std::numeric_limits<double>::infinity();
    double cum_delta_ns = 0.0;
};

// Interleaves moves round-robin by `tactic_name` (preserving intra-tactic analytical rank) so one
// high-fanout tactic cannot starve sibling branches within the same `DecisionStage`.
std::vector<ScheduleMove> interleave_moves_by_tactic(std::vector<ScheduleMove> &moves) {
    std::vector<std::string> order;
    std::unordered_map<std::string, std::vector<size_t>> groups;
    for (size_t i = 0; i < moves.size(); ++i) {
        auto &g = groups[moves[i].tactic_name];
        if (g.empty()) {
            order.push_back(moves[i].tactic_name);
        }
        g.push_back(i);
    }
    std::vector<ScheduleMove> fair;
    fair.reserve(moves.size());
    size_t round = 0;
    while (fair.size() < moves.size()) {
        for (const std::string &tk : order) {
            const auto &g = groups[tk];
            if (round < g.size()) {
                fair.push_back(std::move(moves[g[round]]));
            }
        }
        ++round;
    }
    return fair;
}

void interleave_nodes_by_archetype(std::vector<BeamNode> &nodes) {
    std::stable_sort(nodes.begin(), nodes.end(), [](const BeamNode &a, const BeamNode &b) {
        if (std::abs(a.objective_ns - b.objective_ns) > 1e-6) {
            return a.objective_ns < b.objective_ns;
        }
        return a.cum_delta_ns < b.cum_delta_ns;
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
}

std::vector<DecisionStage> active_stages_in_registry(const TacticContext &ctx,
                                                     const TacticRegistry &registry,
                                                     uint32_t trigger_mask) {
    TacticContext probe = ctx;
    probe.active_triggers = trigger_mask;
    std::array<bool, 4> present = {false, false, false, false};
    for (const TacticDef *t : registry.tactics()) {
        if (probe.matches_triggers(t->triggers) && t->make_proposals != nullptr) {
            present[static_cast<size_t>(t->stage)] = true;
        }
    }
    std::vector<DecisionStage> stages;
    for (DecisionStage st : {DecisionStage::Topology, DecisionStage::Residency,
                             DecisionStage::Mapping, DecisionStage::Envelope}) {
        if (present[static_cast<size_t>(st)]) {
            stages.push_back(st);
        }
    }
    return stages;
}

}  // namespace

std::vector<ScheduleMove> expand_tactical_beam(const TacticContext &ctx,
                                               const std::vector<ScheduleTree> &seeds,
                                               const TacticRegistry &registry,
                                               const TacticalBeamConfig &cfg) {
    if (seeds.empty() || cfg.max_depth <= 0 || cfg.beam_width <= 0 || cfg.max_expansions <= 0) {
        return {};
    }

    const std::vector<DecisionStage> stages =
        active_stages_in_registry(ctx, registry, cfg.trigger_mask);
    if (stages.empty()) {
        return {};
    }

    std::unordered_set<uint64_t> seen;
    std::vector<BeamNode> seed_nodes;
    seed_nodes.reserve(seeds.size());
    for (const ScheduleTree &seed : seeds) {
        seen.insert(seed.structural_hash());
        BeamNode n;
        n.tree = seed;
        n.objective_ns = simulated_objective_ns(
            ctx.dag, ctx.trace, seed, ctx.hw_model, cfg.subgraph_id);
        n.seed_objective_ns = n.objective_ns;
        seed_nodes.push_back(std::move(n));
    }

    const bool envelope_can_fire =
        ctx.hw_model.caps.supports_cuda_max_registers || (cfg.trigger_mask & TacticTrigger::CegarPhase) != 0u;

    // Build top-down expansion passes: stratify across `Topology -> Residency -> Mapping -> Envelope`
    // when multiple stages exist, or iterate `max_depth` passes on a single-stage custom registry.
    std::vector<std::optional<DecisionStage>> passes;
    if (stages.size() == 1) {
        passes.assign(static_cast<size_t>(cfg.max_depth), stages[0]);
    } else {
        for (DecisionStage st : stages) {
            if (st == DecisionStage::Envelope && !envelope_can_fire) {
                continue;
            }
            passes.push_back(st);
        }
    }
    std::vector<BeamNode> beam_nodes;
    std::vector<BeamNode> collected;
    int expansions = 0;

    for (size_t pi = 0; pi < passes.size() && expansions < cfg.max_expansions; ++pi) {
        const std::optional<DecisionStage> stage_filter = passes[pi];
        int substantive_remaining = 0;
        for (size_t k = pi; k < passes.size(); ++k) {
            if (passes[k] != DecisionStage::Envelope || envelope_can_fire) {
                ++substantive_remaining;
            }
        }
        const int remaining_budget = cfg.max_expansions - expansions;
        int pass_budget = remaining_budget;
        if (substantive_remaining > 1) {
            const double share =
                (pi == 0 && stages.size() == 1)            ? std::clamp(cfg.depth0_share, 0.1, 1.0) :
                (stage_filter == DecisionStage::Topology)  ? 0.45 :
                (stage_filter == DecisionStage::Residency) ? 0.45 :
                (stage_filter == DecisionStage::Mapping)   ? 0.85 :
                                                             (1.0 / static_cast<double>(substantive_remaining));
            pass_budget = (std::max)(1, static_cast<int>(std::ceil(remaining_budget * share)));
        }
        const int pass_limit = expansions + (std::min)(remaining_budget, pass_budget);

        // Candidate parents: on multi-stage sweeps, canonical `seed_nodes` (for depth-1 stage moves)
        // plus top `beam_nodes` from earlier stages (`depth < max_depth`, producing `+` chains).
        std::vector<const BeamNode *> parents;
        if (stages.size() > 1 || pi == 0) {
            for (const BeamNode &sn : seed_nodes) {
                parents.push_back(&sn);
            }
        }
        if (cfg.max_depth >= 2) {
            for (const BeamNode &bn : beam_nodes) {
                if (bn.depth < cfg.max_depth) {
                    parents.push_back(&bn);
                }
            }
        }
        if (parents.empty()) {
            break;
        }

        std::vector<std::vector<ScheduleMove>> per_parent_moves;
        per_parent_moves.reserve(parents.size());
        size_t max_len = 0;
        for (const BeamNode *parent : parents) {
            std::vector<ScheduleMove> raw =
                registry.propose_legal_moves(ctx, parent->tree, cfg.trigger_mask, stage_filter);
            std::vector<ScheduleMove> fair = interleave_moves_by_tactic(raw);
            max_len = (std::max)(max_len, fair.size());
            per_parent_moves.push_back(std::move(fair));
        }

        std::vector<BeamNode> stage_children;
        for (size_t mi = 0; mi < max_len && expansions < pass_limit; ++mi) {
            for (size_t ui = 0; ui < parents.size() && expansions < pass_limit; ++ui) {
                if (mi >= per_parent_moves[ui].size()) {
                    continue;
                }
                const BeamNode &parent = *parents[ui];
                ScheduleMove &mv = per_parent_moves[ui][mi];
                if (!seen.insert(mv.candidate.structural_hash()).second) {
                    continue;
                }
                ++expansions;
                const double obj_ns = simulated_objective_ns(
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
                child.depth = parent.depth + 1;
                child.stage = mv.stage;
                child.mutated_funcs = parent.mutated_funcs;
                child.mutated_funcs.insert(mv.mutated_funcs.begin(), mv.mutated_funcs.end());
                child.rationale = mv.rationale;
                child.domains_mask = parent.domains_mask | mv.domains_mask;
                child.objective_ns = obj_ns;
                child.seed_objective_ns = parent.seed_objective_ns;
                child.cum_delta_ns = parent.cum_delta_ns + mv.estimated_delta_ns;
                stage_children.push_back(std::move(child));
            }
        }

        if (stage_children.empty()) {
            continue;
        }
        interleave_nodes_by_archetype(stage_children);
        for (const BeamNode &bn : stage_children) {
            collected.push_back(bn);
        }

        if (stages.size() == 1) {
            if (static_cast<int>(stage_children.size()) > cfg.beam_width) {
                stage_children.resize(static_cast<size_t>(cfg.beam_width));
            }
            beam_nodes = std::move(stage_children);
        } else {
            for (BeamNode &bn : stage_children) {
                if (bn.depth < cfg.max_depth) {
                    beam_nodes.push_back(std::move(bn));
                }
            }
            interleave_nodes_by_archetype(beam_nodes);
            if (static_cast<int>(beam_nodes.size()) > cfg.beam_width) {
                beam_nodes.resize(static_cast<size_t>(cfg.beam_width));
            }
        }
    }

    // Emit collected moves in depth-stratified archetype-diverse order ranked by analytical objective.
    std::stable_sort(collected.begin(), collected.end(), [](const BeamNode &a, const BeamNode &b) {
        if (a.depth != b.depth) {
            return a.depth < b.depth;
        }
        if (std::abs(a.objective_ns - b.objective_ns) > 1e-6) {
            return a.objective_ns < b.objective_ns;
        }
        return a.cum_delta_ns < b.cum_delta_ns;
    });
    std::vector<std::string> d1_order, d2_order;
    std::unordered_map<std::string, std::vector<size_t>> d1_groups, d2_groups;
    for (size_t i = 0; i < collected.size(); ++i) {
        auto &groups = (collected[i].depth <= 1) ? d1_groups : d2_groups;
        auto &order = (collected[i].depth <= 1) ? d1_order : d2_order;
        auto &g = groups[collected[i].chain_name];
        if (g.empty()) {
            order.push_back(collected[i].chain_name);
        }
        g.push_back(i);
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

    std::vector<ScheduleMove> out;
    out.reserve(ordered.size());
    for (BeamNode &bn : ordered) {
        const double delta_ns =
            (std::isfinite(bn.seed_objective_ns) && bn.objective_ns < bn.seed_objective_ns) ?
                (bn.objective_ns - bn.seed_objective_ns) :
                bn.cum_delta_ns;
        out.push_back(ScheduleMove{std::move(bn.chain_name), std::move(bn.target_func),
                                   std::move(bn.tree), delta_ns, bn.subgraph_id,
                                   std::move(bn.mutated_funcs), std::move(bn.rationale),
                                   bn.domains_mask, bn.stage});
    }
    return out;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
