#ifndef HALIDE_PROFILE_GUIDED_TACTICS_TACTICS_H
#define HALIDE_PROFILE_GUIDED_TACTICS_TACTICS_H

// Scheduling tactics: hardware-parametric proposals composed from the `synthesis/Rewrites`
// primitives over the analyzed `FuncGraphInfo` and `HardwareModel` (never raw `Halide::Function`s).

#include "analysis/Analyzer.h"
#include "hardware/Model.h"
#include "runner/Runner.h"
#include "schedule/Simulation.h"
#include "synthesis/Rewrites.h"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Stratified vertical decision stages expanded top-down (`Topology -> Residency -> Mapping -> Envelope`).
enum class DecisionStage : uint8_t {
    Topology = 0,
    Residency = 1,
    Mapping = 2,
    Envelope = 3,
};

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
struct Proposal;
struct ScheduleEstimate;

// Read-only context passed to `TacticDef::explain_applied` and `diagnose_missed`.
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
struct TacticContext {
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
    // Shared analytical estimate of `base_tree` populated by Stage 1 (`Estimate`).
    const ScheduleEstimate *estimate = nullptr;
    // Optional sink for counterfactual gate-skip notes emitted via `DecisionCursor::skip`.
    DecisionLog *missed_log = nullptr;

    bool wants_seed() const {
        const bool has_phase = (active_triggers & TacticTrigger::PhaseMask) != 0u;
        return !has_phase ||
               (active_triggers & (TacticTrigger::Seed | TacticTrigger::GroupMerge)) != 0u;
    }
    bool wants_cegar() const {
        return (active_triggers & TacticTrigger::CegarPhase) != 0u;
    }
    bool matches_triggers(uint32_t tactic_triggers) const {
        if ((tactic_triggers & active_triggers) == 0u) {
            return false;
        }
        const uint32_t req_phase = active_triggers & TacticTrigger::PhaseMask;
        const uint32_t t_phase = tactic_triggers & TacticTrigger::PhaseMask;
        return req_phase == 0u || t_phase == 0u || (t_phase & req_phase) != 0u;
    }

    TacticContext with_telemetry(const std::map<std::string, FuncProfileMetrics> *t) const {
        TacticContext c = *this;
        c.telemetry = t;
        return c;
    }
    TacticContext with_baseline(const ScheduleTree *b) const {
        TacticContext c = *this;
        c.baseline_tree = b;
        return c;
    }
    TacticContext with_bottlenecks(const std::vector<int> *b) const {
        TacticContext c = *this;
        c.bottleneck_indices = b;
        return c;
    }
    TacticContext with_subgraph(int sg_id) const {
        TacticContext c = *this;
        c.target_subgraph_id = sg_id;
        return c;
    }
    TacticContext with_missed_log(DecisionLog *log_ptr) const {
        TacticContext c = *this;
        c.missed_log = log_ptr;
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
    DecisionStage stage = DecisionStage::Topology;
};

// A scheduling tactic: a named, stateless set of functions dispatched by `TacticRegistry`
// through the `Estimate -> Propose -> Synthesize -> Constrain` pipeline.
struct TacticDef {
    std::string_view name;
    // Search phases and bottleneck symptoms (`TacticTrigger` bits) this tactic responds to.
    uint32_t triggers = TacticTrigger::All;
    // Declarative `Propose` hook: appends plain-data `Proposal` records materialized and
    // constrained by `proposals/Proposals`.
    void (*make_proposals)(const TacticContext &ctx,
                           const ScheduleTree &base_tree,
                           std::vector<Proposal> &out) = nullptr;
    // Optional post-hoc recognition: if this tactic's pattern is active on `func_idx` in `ctx.tree`
    // (used when explaining schedules without attached search provenance), returns a short
    // plain-language sentence describing it; otherwise empty.
    std::string (*explain_applied)(const ExplainContext &ctx, int func_idx) = nullptr;
    // Optional counterfactual diagnostic: if this tactic did NOT fire on `func_idx` in `ctx.tree`
    // but its algebra/cost trigger looks compelling, returns a short check note (without the
    // "Check: " prefix); otherwise empty.
    std::string (*diagnose_missed)(const ExplainContext &ctx, int func_idx) = nullptr;
    // Stratified decision stage (`Topology`, `Residency`, `Mapping`, `Envelope`).
    DecisionStage stage = DecisionStage::Topology;
};

class TacticRegistry {
public:
    // Registers `tactic`, which must outlive the registry.
    void register_tactic(const TacticDef &tactic) {
        tactics_.push_back(&tactic);
    }
    const std::vector<const TacticDef *> &tactics() const {
        return tactics_;
    }

    // Proposes raw, un-legalized `ScheduleMove`s across matching registered tactics.
    std::vector<ScheduleMove> propose_raw_moves(
        const TacticContext &ctx,
        const ScheduleTree &base_tree,
        uint32_t trigger_mask = TacticTrigger::SeedAll,
        std::optional<DecisionStage> stage_filter = std::nullopt) const;

    // Proposes legal, deduplicated, analytical-delta-ranked `ScheduleMove`s across matching tactics.
    std::vector<ScheduleMove> propose_legal_moves(
        const TacticContext &ctx,
        const ScheduleTree &base_tree,
        uint32_t trigger_mask = TacticTrigger::SeedAll,
        std::optional<DecisionStage> stage_filter = std::nullopt) const;

    // Proposes legal moves restricted to a single `DecisionStage`.
    std::vector<ScheduleMove> propose_stage_moves(
        const TacticContext &ctx,
        const ScheduleTree &base_tree,
        DecisionStage stage,
        uint32_t trigger_mask = TacticTrigger::SeedAll) const {
        return propose_legal_moves(ctx, base_tree, trigger_mask, stage);
    }

    // Returns the process-wide default registry containing the 4 stratified hierarchical decision
    // trees (`TopologyTree`, `ResidencyTree`, `MappingTree`, `EnvelopeTree`).
    static const TacticRegistry &default_registry();

private:
    std::vector<const TacticDef *> tactics_;
};

// Classifies measured per-Func bottleneck telemetry into active `TacticTrigger` symptom bits.
//
// What it does: Maps observed runtime counters on `node` to one or more symptom triggers
//   (`MemoryBound`, `ComputeBound`, `GatherScatter`, `LowParallelism`, `LaunchBound`).
// How it does it: Compares ALU/byte ratio, active thread utilization, gather/scatter counts,
//   and kernel time against `SearchConfig` thresholds and `HardwareModel` topology.
// Results: Returns a `TacticTrigger` bitmask used by Phase 4 CEGAR to activate only the
//   tactics relevant to the observed bottleneck.
uint32_t classify_bottleneck_triggers(const FuncNode &node,
                                      const FuncProfileMetrics &metrics,
                                      const HardwareModel &hw_model,
                                      const SearchConfig &stune);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TACTICS_TACTICS_H
