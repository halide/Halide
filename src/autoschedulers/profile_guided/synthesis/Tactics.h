#ifndef HALIDE_PROFILE_GUIDED_SYNTHESIS_TACTICS_H
#define HALIDE_PROFILE_GUIDED_SYNTHESIS_TACTICS_H

// Level-B hardware-parametric macro-tactics composed from Level-A `PrimitiveRewrites`
// over `ProgramAlgebra`, `HardwareModel`, and `ScheduleState` (zero raw `Halide::Function` ASTs).

#include "analysis/Analyzer.h"
#include "hardware/Model.h"
#include "runner/Runner.h"
#include "schedule/State.h"
#include "synthesis/Rewrites.h"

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

// Inputs shared by all tactics. Construct with `{dag, trace, target, hw_model, tuning}` and add
// the optional profile-driven inputs with the `with_*` setters.
struct TacticalContext {
    const FuncGraphInfo &dag;
    const TraceReport *trace = nullptr;
    const Target &target;
    const HardwareModel &hw_model;
    const TuningConfig &tuning;
    // Measured per-Func metrics of `base_tree`; BottleneckRefinement ranks bottlenecks from it.
    const std::map<std::string, FuncProfileMetrics> *telemetry = nullptr;
    // Fallback root schedule that outward-hoisting moves copy a Func's spec from.
    const ScheduleTree *baseline_tree = nullptr;
    // Explicit bottleneck Func indices; overrides ranking `telemetry` when set.
    const std::vector<int> *bottleneck_indices = nullptr;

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
};

struct ScheduleMove {
    std::string tactic_name;
    std::string target_func;
    ScheduleTree candidate;
    double estimated_delta_ns = 0.0;
    int subgraph_id = 0;
    std::set<std::string> mutated_funcs;
};

class ScheduleTactic {
public:
    virtual ~ScheduleTactic() = default;
    virtual std::string_view name() const = 0;
    virtual void propose(const TacticalContext &ctx,
                         const ScheduleTree &base_tree,
                         std::vector<ScheduleMove> &out) const = 0;
};

class TacticRegistry {
public:
    TacticRegistry() = default;

    void register_tactic(std::unique_ptr<ScheduleTactic> tactic);
    const std::vector<std::unique_ptr<ScheduleTactic>> &tactics() const {
        return tactics_;
    }

    // Proposes raw un-legalized `ScheduleMove`s across all registered tactics.
    std::vector<ScheduleMove> propose_raw_moves(const TacticalContext &ctx,
                                                const ScheduleTree &base_tree) const;

    // Proposes deduplicated, legalized `ScheduleMove`s across all registered tactics,
    // ranked ascending by `estimated_delta_ns` (most negative = highest priority first).
    std::vector<ScheduleMove> propose_moves(const TacticalContext &ctx,
                                            const ScheduleTree &base_tree) const;

    // Convenience wrapper returning deduplicated `ScheduleTree` candidates in priority order.
    std::vector<ScheduleTree> propose_candidates(const TacticalContext &ctx,
                                                 const ScheduleTree &base_tree) const;

    // GroupMerge, GatherSplitCone, SlicePyramidHoist, ContractionMicroKernel,
    // ScatterPrivatization, and BottleneckRefinement. Seeds Phase 2 candidate pools
    // (`enumerate_subgraph_candidates`) and drives the Phase 4 group-merge passes.
    // BottleneckRefinement proposes nothing without telemetry or bottleneck indices.
    static const TacticRegistry &default_registry();

    // FuseSiblings, SynthesizeGuards, and BottleneckRefinement: the Phase 4 CEGAR neighborhood
    // around the current best schedule.
    static const TacticRegistry &cegar_registry();

private:
    std::vector<std::unique_ptr<ScheduleTactic>> tactics_;
};

// Phase 4 CEGAR bottleneck-refinement tactic (implemented in `synthesis/CegarTactics.cpp`).
std::unique_ptr<ScheduleTactic> make_bottleneck_refinement_tactic();

// Small move-construction helpers shared between `Tactics.cpp` and `CegarTactics.cpp`.
inline void emit_move(std::vector<ScheduleMove> &out,
                      std::string tactic_name,
                      const std::string &target_func,
                      ScheduleTree cand,
                      int subgraph_id,
                      std::set<std::string> mutated_funcs,
                      double delta_ns) {
    out.push_back(ScheduleMove{std::move(tactic_name), target_func, std::move(cand), delta_ns,
                               subgraph_id, std::move(mutated_funcs)});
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

#endif  // HALIDE_PROFILE_GUIDED_SYNTHESIS_TACTICS_H
