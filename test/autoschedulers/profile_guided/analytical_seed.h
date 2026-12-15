#ifndef PGAS_TEST_ANALYTICAL_SEED_H
#define PGAS_TEST_ANALYTICAL_SEED_H

// The deterministic "analytical seed" snapshotted by the golden and round-trip tests: the
// baseline schedule after recompute-vs-store inlining and hardware legalization, scored by the
// static `ScheduleState` model.

#include "Config.h"
#include "analysis/Recompute.h"
#include "hardware/Model.h"
#include "schedule/Simulation.h"
#include "synthesis/Candidates.h"
#include "synthesis/Legalize.h"

#include <limits>

namespace pgas_golden {

struct AnalyticalSeed {
    Halide::Internal::Autoscheduler::ProfileGuided::ScheduleTree tree;
    double score_ns = std::numeric_limits<double>::infinity();
};

inline AnalyticalSeed analytical_seed(const Halide::Internal::Autoscheduler::ProfileGuided::FuncGraphInfo &dag,
                                      const Halide::Target &target,
                                      const Halide::Internal::Autoscheduler::ProfileGuided::HardwareModel &hm,
                                      const Halide::Internal::Autoscheduler::ProfileGuided::TuningConfig &tuning) {
    using namespace Halide::Internal::Autoscheduler::ProfileGuided;
    AnalyticalSeed seed;
    seed.tree = generate_baseline_schedule(dag, target, hm.raw_profile, tuning);
    inline_cheaper_to_recompute(seed.tree, dag);
    apply_hardware_binding_and_legality(seed.tree, dag, nullptr, target, hm.raw_profile, tuning.grammar);
    const ScheduleDiagnosis diag = analyze_schedule_state(dag, nullptr, seed.tree, hm);
    if (diag.legal && diag.capacities_feasible) {
        seed.score_ns = diag.total_objective_ns;
    }
    return seed;
}

}  // namespace pgas_golden

#endif  // PGAS_TEST_ANALYTICAL_SEED_H
