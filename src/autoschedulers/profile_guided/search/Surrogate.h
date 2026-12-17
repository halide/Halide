#ifndef HALIDE_PROFILE_GUIDED_SEARCH_SURROGATE_H
#define HALIDE_PROFILE_GUIDED_SEARCH_SURROGATE_H

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "estimates/CostAlgebra.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "runner/Runner.h"
#include "schedule/Schedule.h"
#include "schedule/Simulation.h"

#include <array>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Online Ephemeral Surrogate Model Suite (`SurrogateMode`):
//   - LinearNNLS:   Relative-error weighted (w_i = 1/y_i^2), scale-invariant (D = diag(beta_0^{-1})),
//                   sample-adaptive (lambda(N) = lambda_0 / max(1, N / 8)) Lawson-Hanson NNLS.
//   - RooflineMax:  Piecewise-linear bottleneck max(ALU, L1, L2, DRAM) + sync + gather.
//   - PairwiseRank: Within-Func pairwise squared-hinge ranking refinement.
//   - Hybrid:       RooflineMax + PairwiseRank + per-stage 4D Matern-5/2 GP (Expected Improvement).
class SurrogateModel {
public:
    static constexpr int kNumFeatures = 6;
    using FeatureVec = std::array<double, kNumFeatures>;
    using NumericCoords4D = std::array<double, 4>;  // [log2(tx), log2(ty), log2(unroll), placement_depth]

private:
    struct StageObservation {
        FeatureVec x{};
        double y_ns = 0.0;
        std::string func_name;
        NumericCoords4D coords4d{};
        bool has_coords = false;
    };

    FeatureVec prior_weights_{};
    FeatureVec weights_{};
    SurrogateMode active_mode_ = SurrogateMode::LinearNNLS;
    std::vector<StageObservation> observations_;

public:
    explicit SurrogateModel(const HardwareModel &hw_model);
    explicit SurrogateModel(const HardwareProfile &hw);

    static FeatureVec compute_roofline_prior(const HardwareProfile &hw);
    static NumericCoords4D extract_numeric_coords(const FuncScheduleSpec &spec);

    static FeatureVec extract_features(const FuncScheduleSpec &spec,
                                       const FuncNode &node,
                                       const FuncProfileMetrics *metrics,
                                       const HardwareProfile &hw,
                                       const EvaluatedFuncState *eval_state = nullptr);

    static FeatureVec extract_features_from_cost_terms(const StageCostTerms &terms,
                                                       const FuncProfileMetrics *metrics = nullptr);

    // Records an un-profiled subgraph/group wall-clock measurement against `CostAlgebra` cost
    // terms and the primary sink Func's 4D numeric tile/unroll coordinates.
    void record_subgraph_wall_observation(const ScheduleTree &cand,
                                          const FuncGraphInfo &dag,
                                          const TraceReport &trace,
                                          const Subgraph &sg,
                                          const HardwareModel &hw_model,
                                          const PrunerConfig &ptune,
                                          double measured_wall_ns);

    void add_observation(const FeatureVec &x,
                         double measured_time_ns,
                         const std::string &func_name = "",
                         const NumericCoords4D *coords = nullptr);

    size_t num_observations() const {
        return observations_.size();
    }
    size_t num_func_observations(const std::string &func_name) const;

    // Refits the weights to all observations in `mode`.
    void fit(double ridge_lambda, SurrogateMode mode);

    double predict_ns(const FeatureVec &x) const;

    // Score for a candidate schedule of `func_name`: in `Hybrid` mode with at least 4 recent
    // observations of that Func, the Expected Improvement of a per-Func 4D Matern-5/2 Gaussian
    // Process over the numeric tile/unroll coordinates (`*used_gp` is set to true); otherwise
    // `predict_ns(x)`.
    double predict_func_candidate_score_ns(const std::string &func_name,
                                           const FuncScheduleSpec &spec,
                                           const FeatureVec &x,
                                           bool *used_gp = nullptr) const;

    const FeatureVec &weights() const {
        return weights_;
    }
    const FeatureVec &prior_weights() const {
        return prior_weights_;
    }
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SEARCH_SURROGATE_H
