#ifndef HALIDE_PROFILE_GUIDED_TACTICS_TACTICS_H
#define HALIDE_PROFILE_GUIDED_TACTICS_TACTICS_H

// Level-B hardware-parametric macro-tactics composed from Level-A `PrimitiveRewrites`
// over `ProgramAlgebra`, `HardwareModel`, and `ScheduleState` (zero raw `Halide::Function` ASTs).

#include "analysis/Analyzer.h"
#include "hardware/Model.h"
#include "runner/Runner.h"
#include "schedule/State.h"
#include "synthesis/Rewrites.h"

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Trigger bitmask declaring which search phases and bottleneck symptoms a tactic responds to.
namespace TacticTrigger {
constexpr uint32_t None = 0u;
constexpr uint32_t Seed = 1u << 0;            // Phase 2 seeding & structural candidates
constexpr uint32_t GroupMerge = 1u << 1;      // Phase 3b group merging
constexpr uint32_t MemoryBound = 1u << 2;     // Low ALU/byte, cache misses, DRAM spills
constexpr uint32_t ComputeBound = 1u << 3;    // High ALU/byte, register pressure, scalarized SIMD
constexpr uint32_t GatherScatter = 1u << 4;   // Gathers/scatters, layout transposes
constexpr uint32_t LowParallelism = 1u << 5;  // Underutilized threads or small task count
constexpr uint32_t LaunchBound = 1u << 6;     // Launch/fusion/sibling overhead
constexpr uint32_t CegarPhase = 1u << 7;      // Phase 4 CEGAR bottleneck refinement
constexpr uint32_t PhaseMask = Seed | GroupMerge | CegarPhase;
constexpr uint32_t SeedAll =
    Seed | GroupMerge | MemoryBound | ComputeBound | GatherScatter | LowParallelism | LaunchBound;
constexpr uint32_t Cegar =
    CegarPhase | MemoryBound | ComputeBound | GatherScatter | LowParallelism | LaunchBound;
constexpr uint32_t All = Seed | GroupMerge | Cegar;
}  // namespace TacticTrigger

struct DecisionLog;

// Read-only context passed to `ScheduleTactic::explain_applied` and `diagnose_missed`.
struct ExplainContext {
    const FuncGraphInfo &dag;
    const ScheduleTree &tree;
    const Target &target;
    const HardwareModel &hw_model;
    const TuningConfig &tuning;
    const DecisionLog *log = nullptr;
};

// Inputs shared by all tactics. Construct with `{dag, trace, target, hw_model, tuning}` and add
// the optional profile-driven inputs with the `with_*` setters.
struct TacticalContext {
    const FuncGraphInfo &dag;
    const TraceReport *trace = nullptr;
    const Target &target;
    const HardwareModel &hw_model;
    const TuningConfig &tuning;
    // Measured per-Func metrics of `base_tree`; CEGAR tactics rank bottlenecks from it.
    const std::map<std::string, FuncProfileMetrics> *telemetry = nullptr;
    // Fallback root schedule that outward-hoisting moves copy a Func's spec from.
    const ScheduleTree *baseline_tree = nullptr;
    // Explicit bottleneck Func indices; overrides ranking `telemetry` when set.
    const std::vector<int> *bottleneck_indices = nullptr;
    // Optional subgraph scope; when >= 0, whole-subgraph tactics target only this subgraph.
    int target_subgraph_id = -1;
    // Trigger mask active for the current `TacticRegistry::propose_*` dispatch.
    uint32_t active_triggers = TacticTrigger::SeedAll;

    bool wants_seed() const {
        const bool has_phase = (active_triggers & TacticTrigger::PhaseMask) != 0u;
        return !has_phase ||
               (active_triggers & (TacticTrigger::Seed | TacticTrigger::GroupMerge)) != 0u;
    }
    bool wants_cegar() const {
        return (active_triggers & TacticTrigger::CegarPhase) != 0u;
    }

    TacticalContext with_telemetry(const std::map<std::string, FuncProfileMetrics> *t) const {
        TacticalContext c = *this;
        c.telemetry = t;
        return c;
    }
    TacticalContext with_baseline(const ScheduleTree *b) const {
        TacticalContext c = *this;
        c.baseline_tree = b;
        return c;
    }
    TacticalContext with_bottlenecks(const std::vector<int> *b) const {
        TacticalContext c = *this;
        c.bottleneck_indices = b;
        return c;
    }
    TacticalContext with_subgraph(int sg_id) const {
        TacticalContext c = *this;
        c.target_subgraph_id = sg_id;
        return c;
    }
};

struct ScheduleMove {
    std::string tactic_name;
    std::string target_func;
    ScheduleTree candidate;
    double estimated_delta_ns = 0.0;
    int subgraph_id = 0;
    std::set<std::string> mutated_funcs;
    std::string rationale;
    uint32_t domains_mask = 0;
};

class ScheduleTactic {
public:
    virtual ~ScheduleTactic() = default;
    virtual std::string_view name() const = 0;
    virtual uint32_t triggers() const {
        return TacticTrigger::All;
    }
    virtual void propose(const TacticalContext &ctx,
                         const ScheduleTree &base_tree,
                         std::vector<ScheduleMove> &out) const = 0;

    // Post-hoc recognition: if this tactic's pattern is active on `func_idx` in `ctx.tree`
    // (used when explaining schedules without attached search provenance), return a short
    // plain-language sentence describing it; otherwise return empty.
    virtual std::string explain_applied(const ExplainContext &, int) const {
        return {};
    }

    // Counterfactual diagnostic: if this tactic did NOT fire on `func_idx` in `ctx.tree` but its
    // algebra/cost trigger looks compelling, return a short check note (without the "Check: "
    // prefix); otherwise return empty.
    virtual std::string diagnose_missed(const ExplainContext &, int) const {
        return {};
    }
};

class TacticRegistry {
public:
    TacticRegistry() = default;

    void register_tactic(std::unique_ptr<ScheduleTactic> tactic);
    const std::vector<std::unique_ptr<ScheduleTactic>> &tactics() const {
        return tactics_;
    }

    // Proposes raw un-legalized `ScheduleMove`s across registered tactics matching `trigger_mask`.
    std::vector<ScheduleMove> propose_raw_moves(const TacticalContext &ctx,
                                                const ScheduleTree &base_tree,
                                                uint32_t trigger_mask = TacticTrigger::SeedAll) const;

    // Proposes deduplicated, legalized `ScheduleMove`s across matching registered tactics,
    // ranked ascending by `estimated_delta_ns` (most negative = highest priority first).
    std::vector<ScheduleMove> propose_moves(const TacticalContext &ctx,
                                            const ScheduleTree &base_tree,
                                            uint32_t trigger_mask = TacticTrigger::SeedAll) const;

    // Convenience wrapper returning deduplicated `ScheduleTree` candidates in priority order.
    std::vector<ScheduleTree> propose_candidates(const TacticalContext &ctx,
                                                 const ScheduleTree &base_tree,
                                                 uint32_t trigger_mask = TacticTrigger::SeedAll) const;

    // Unified registry containing all 10 orthogonal verb-noun tactics across all search phases
    // (`FuseSubgraph`, `PlaceFunc`, `SplitConsumers`, `SchedulePyramid`, `TileReduction`,
    // `ParallelizeReduction`, `StageOperand`, `TuneLoops`, `ReorderStorage`, `TuneExecution`),
    // routed purely by `trigger_mask` and inspected by `ScheduleExplainer`.
    static const TacticRegistry &default_registry();

private:
    std::vector<std::unique_ptr<ScheduleTactic>> tactics_;
};

// Classifies measured bottleneck counters on `node` into active `TacticTrigger` bits.
uint32_t classify_bottleneck_triggers(const FuncNode &node,
                                      const FuncProfileMetrics &metrics,
                                      const HardwareModel &hw_model,
                                      const SearchConfig &stune);

// Small move-construction helpers shared across tactic implementations.
inline void emit_move(std::vector<ScheduleMove> &out,
                      std::string tactic_name,
                      const std::string &target_func,
                      ScheduleTree cand,
                      int subgraph_id,
                      std::set<std::string> mutated_funcs,
                      double delta_ns,
                      std::string rationale = {},
                      uint32_t domains_mask = 0) {
    if (!rationale.empty()) {
        auto stamp = [&](const std::string &fname) {
            if (FuncScheduleSpec *fs = cand.find_func(fname)) {
                record_tactic_attribution(
                    *fs, TacticAttribution{tactic_name, rationale, domains_mask, -1.0, -1.0});
            }
        };
        if (!mutated_funcs.empty()) {
            for (const std::string &fn : mutated_funcs) {
                stamp(fn);
            }
        } else if (!target_func.empty()) {
            stamp(target_func);
        }
    }
    out.push_back(ScheduleMove{std::move(tactic_name), target_func, std::move(cand), delta_ns,
                               subgraph_id, std::move(mutated_funcs), std::move(rationale),
                               domains_mask});
}

inline bool has_staging(const FuncScheduleSpec &spec, StagingKind kind) {
    for (const StagingSpec &vn : spec.stagings) {
        if (vn.kind == kind) {
            return true;
        }
    }
    return false;
}

inline void clear_placement_anchors(FuncScheduleSpec &spec) {
    spec.placement = PlacementKind::ComputeRoot;
    spec.compute_at_func.clear();
    spec.compute_at_var.clear();
    spec.store_at_func.clear();
    spec.store_at_var.clear();
    spec.fold_storage.reset();
    spec.hoist_storage = false;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TACTICS_TACTICS_H
