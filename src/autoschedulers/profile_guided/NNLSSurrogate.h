#ifndef HALIDE_PGAS_NNLS_SURROGATE_H
#define HALIDE_PGAS_NNLS_SURROGATE_H

#include "DAGAnalyzer.h"
#include "HardwareProfile.h"
#include "SandboxedRunner.h"
#include "ScheduleTree.h"

#include <array>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

// 6-feature Roofline-regularized Non-Negative Least Squares (NNLS) surrogate:
//   x[0]: Effective ALU ops (GFLOP-equivalent = ops * 1e-9)
//   x[1]: L1-resident vector load/store GB
//   x[2]: L2-resident tile/line-buffer GB
//   x[3]: DRAM + host<->device transfer GB
//   x[4]: Parallel task / kernel launch & heap allocation count (thousands)
//   x[5]: Scalarization + 4x gather/scatter penalty operations (millions)
// Target y is measured time in nanoseconds.
class NNLSSurrogate {
public:
    static constexpr int kNumFeatures = 6;
    using FeatureVec = std::array<double, kNumFeatures>;

private:
    FeatureVec prior_weights_{};
    FeatureVec weights_{};
    std::vector<FeatureVec> samples_x_;
    std::vector<double> samples_y_ns_;

public:
    explicit NNLSSurrogate(const HardwareProfile &hw);

    static FeatureVec compute_roofline_prior(const HardwareProfile &hw);

    static FeatureVec extract_features(const FuncScheduleSpec &spec,
                                       const FuncNode &node,
                                       const FuncProfileMetrics *metrics,
                                       const HardwareProfile &hw);

    void add_observation(const FeatureVec &x, double measured_time_ns);
    size_t num_observations() const {
        return samples_x_.size();
    }

    // Solves min_{beta >= 0} ||X * beta - y||_2^2 + ridge_lambda * ||beta - prior||_2^2
    // via self-contained Lawson-Hanson active-set NNLS.
    void fit(double ridge_lambda = 1.0);

    double predict_ns(const FeatureVec &x) const;

    const FeatureVec &weights() const {
        return weights_;
    }
    const FeatureVec &prior_weights() const {
        return prior_weights_;
    }
};

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PGAS_NNLS_SURROGATE_H
