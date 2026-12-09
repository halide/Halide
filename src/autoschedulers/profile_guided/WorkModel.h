#ifndef HALIDE_PROFILE_GUIDED_WORK_MODEL_H
#define HALIDE_PROFILE_GUIDED_WORK_MODEL_H

#include "Analyzer.h"

#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Schedule-independent lower bounds on what any schedule of a pipeline must do: every Func
// stage evaluated exactly once over its estimated domain (no recompute), and every pipeline
// input read and output written exactly once.
struct StageWork {
    std::string func_name;
    int stage_index = 0;
    int64_t points = 0;
    OpCounts ops_per_point;
};

// A producer read through data-dependent indices. On gathered dims each consumer point needs
// only `distinct_index_exprs_per_dim` values, not the whole extent bounds inference assumes, so
// recomputing the producer per consumer point evaluates `points_if_recomputed` points instead of
// the `points_at_root` that materializing all of it costs.
struct GatherWork {
    std::string producer;
    std::string consumer;
    int64_t points_at_root = 0;
    int64_t points_if_recomputed = 0;
};

struct PipelineWork {
    std::vector<StageWork> stages;
    std::vector<GatherWork> gathers;
    int64_t input_bytes = 0;
    int64_t output_bytes = 0;
    int64_t float_ops = 0;
    int64_t int_ops = 0;
    int64_t narrow_ops = 0;
    int64_t transcendental_ops = 0;
};

PipelineWork compute_pipeline_work(const FuncGraphInfo &dag);

void save_pipeline_work_json(const PipelineWork &work, const std::string &path);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_WORK_MODEL_H
