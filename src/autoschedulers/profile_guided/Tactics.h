#ifndef HALIDE_PROFILE_GUIDED_TACTICS_H
#define HALIDE_PROFILE_GUIDED_TACTICS_H

// Level-B hardware-parametric macro-tactics composed from Level-A `PrimitiveRewrites`
// over `ProgramAlgebra`, `HardwareModel`, and `ScheduleState` (zero raw `Halide::Function` ASTs).

#include "Analyzer.h"
#include "HardwareModel.h"
#include "PrimitiveRewrites.h"
#include "SandboxedRunner.h"
#include "ScheduleState.h"

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct TacticalContext {
    const FuncGraphInfo &dag;
    const TraceReport *trace = nullptr;
    const Target &target;
    const HardwareModel &hw_model;
    const TuningConfig &tuning;
    const std::map<std::string, FuncProfileMetrics> *telemetry = nullptr;
};

struct ScheduleMove {
    std::string tactic_name;
    std::string target_func;
    ScheduleTree candidate;
    double estimated_delta_ns = 0.0;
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

    // Proposes deduplicated, legalized `ScheduleMove`s across all registered tactics,
    // ranked ascending by `estimated_delta_ns` (most negative = largest estimated speedup first).
    std::vector<ScheduleMove> propose_moves(const TacticalContext &ctx,
                                            const ScheduleTree &base_tree) const;

    // Convenience wrapper returning deduplicated `ScheduleTree` candidates in priority order.
    std::vector<ScheduleTree> propose_candidates(const TacticalContext &ctx,
                                                 const ScheduleTree &base_tree) const;

    static const TacticRegistry &default_registry();

private:
    std::vector<std::unique_ptr<ScheduleTactic>> tactics_;
};

// Built-in Level-B Macro-Tactic factories:
std::unique_ptr<ScheduleTactic> make_group_merge_tactic();
std::unique_ptr<ScheduleTactic> make_gather_split_cone_tactic();
std::unique_ptr<ScheduleTactic> make_slice_pyramid_hoist_tactic();
std::unique_ptr<ScheduleTactic> make_contraction_micro_kernel_tactic();
std::unique_ptr<ScheduleTactic> make_scatter_privatization_tactic();
std::unique_ptr<ScheduleTactic> make_bottleneck_refinement_tactic();

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_TACTICS_H
