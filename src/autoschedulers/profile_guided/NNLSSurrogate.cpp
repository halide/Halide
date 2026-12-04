#include "NNLSSurrogate.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {
namespace {

using Vec6 = NNLSSurrogate::FeatureVec;
using Mat6 = std::array<Vec6, NNLSSurrogate::kNumFeatures>;

double stage_rvar_scale(const StageAnalysis &stage, int64_t root_points) {
    if (stage.rvars.empty()) {
        return 1.0;
    }
    double rvar_vol = 1.0;
    for (const auto &rv : stage.rvars) {
        rvar_vol *= static_cast<double>(std::max<int64_t>(1, rv.extent_est));
    }
    if (stage.has_scatter_store || stage.motif == StageMotif::HistogramScatter) {
        double pure_vol = 1.0;
        for (const auto &pd : stage.pure_dims) {
            pure_vol *= static_cast<double>(std::max<int64_t>(1, pd.extent_est));
        }
        return (pure_vol * rvar_vol) / static_cast<double>(std::max<int64_t>(1, root_points));
    }
    return rvar_vol;
}

void classify_traffic_gb(const FuncScheduleSpec &spec,
                         const FuncNode &node,
                         const HardwareProfile &hw,
                         double total_gb,
                         double dev_copy_gb,
                         Vec6 &x) {
    const uint64_t l1_cap = std::max<uint64_t>(1024, hw.cache_hierarchy.l1d_bytes_per_core);
    const uint64_t l2_cap = std::max<uint64_t>(l1_cap, hw.cache_hierarchy.l2_bytes_per_core);
    x[3] += dev_copy_gb;
    if (total_gb <= 0.0) {
        return;
    }

    if (spec.placement == PlacementKind::ComputeRoot) {
        const double root_bytes = static_cast<double>(std::max<int64_t>(1, node.estimated_root_bytes));
        if (root_bytes <= static_cast<double>(l1_cap)) {
            x[1] += 0.8 * total_gb;
            x[2] += 0.2 * total_gb;
        } else if (root_bytes <= static_cast<double>(l2_cap)) {
            x[1] += 0.2 * total_gb;
            x[2] += 0.8 * total_gb;
        } else {
            const double dram_frac = std::clamp(1.0 - static_cast<double>(l2_cap) / root_bytes, 0.5, 0.95);
            x[2] += (1.0 - dram_frac) * total_gb;
            x[3] += dram_frac * total_gb;
        }
    } else if (spec.placement == PlacementKind::StoreAtComputeAt) {
        if (spec.est_l2_bytes > l2_cap) {
            const double dram_frac = std::clamp(
                1.0 - static_cast<double>(l2_cap) / static_cast<double>(spec.est_l2_bytes), 0.2, 0.8);
            x[1] += 0.3 * (1.0 - dram_frac) * total_gb;
            x[2] += 0.7 * (1.0 - dram_frac) * total_gb;
            x[3] += dram_frac * total_gb;
        } else {
            const double l1_share =
                (spec.fold_storage.has_value() || (spec.est_l2_bytes > 0 && spec.est_l2_bytes <= l1_cap)) ? 0.6 : 0.4;
            x[1] += l1_share * total_gb;
            x[2] += (1.0 - l1_share) * total_gb;
        }
    } else {
        const uint64_t tile_bytes =
            (spec.placement == PlacementKind::ComputeInline) ?
                0 :
                ((spec.est_l1_bytes > 0) ?
                     spec.est_l1_bytes :
                     static_cast<uint64_t>(std::max(1, spec.tile_x)) *
                         static_cast<uint64_t>(std::max(1, spec.tile_y)) *
                         static_cast<uint64_t>(std::max(1, node.bytes_per_point)));
        if (tile_bytes <= l1_cap) {
            x[1] += total_gb;
        } else if (tile_bytes <= l2_cap) {
            x[2] += total_gb;
        } else {
            x[2] += 0.5 * total_gb;
            x[3] += 0.5 * total_gb;
        }
    }
}

bool solve_passive_subsystem(const Mat6 &A,
                             const Vec6 &b,
                             const std::array<bool, NNLSSurrogate::kNumFeatures> &passive,
                             Vec6 &z_out) {
    z_out.fill(0.0);
    std::array<int, NNLSSurrogate::kNumFeatures> idx{};
    int m = 0;
    double max_diag = 0.0;
    for (int k = 0; k < NNLSSurrogate::kNumFeatures; ++k) {
        if (passive[k]) {
            idx[m++] = k;
            max_diag = std::max(max_diag, std::abs(A[k][k]));
        }
    }
    if (m == 0) {
        return true;
    }

    Mat6 M{};
    Vec6 rhs{};
    for (int r = 0; r < m; ++r) {
        rhs[r] = b[idx[r]];
        for (int c = 0; c < m; ++c) {
            M[r][c] = A[idx[r]][idx[c]];
        }
    }

    const double pivot_tol = 1e-12 * std::max(1.0, max_diag);
    for (int col = 0; col < m; ++col) {
        int pivot = col;
        double best = std::abs(M[col][col]);
        for (int r = col + 1; r < m; ++r) {
            const double cand = std::abs(M[r][col]);
            if (cand > best) {
                best = cand;
                pivot = r;
            }
        }
        if (!std::isfinite(best) || best <= pivot_tol) {
            return false;
        }
        if (pivot != col) {
            std::swap(M[col], M[pivot]);
            std::swap(rhs[col], rhs[pivot]);
        }
        for (int r = col + 1; r < m; ++r) {
            const double factor = M[r][col] / M[col][col];
            M[r][col] = 0.0;
            for (int c = col + 1; c < m; ++c) {
                M[r][c] -= factor * M[col][c];
            }
            rhs[r] -= factor * rhs[col];
        }
    }

    for (int r = m - 1; r >= 0; --r) {
        double sum = rhs[r];
        for (int c = r + 1; c < m; ++c) {
            sum -= M[r][c] * rhs[c];
        }
        rhs[r] = sum / M[r][r];
        if (!std::isfinite(rhs[r])) {
            return false;
        }
        z_out[idx[r]] = rhs[r];
    }
    return true;
}

void solve_nnls_coordinate_descent(const Mat6 &A, const Vec6 &b, Vec6 &gamma) {
    for (int sweep = 0; sweep < 200; ++sweep) {
        double max_delta = 0.0;
        for (int k = 0; k < NNLSSurrogate::kNumFeatures; ++k) {
            if (A[k][k] <= 1e-15 || !std::isfinite(A[k][k])) {
                gamma[k] = 0.0;
                continue;
            }
            double residual = b[k];
            for (int j = 0; j < NNLSSurrogate::kNumFeatures; ++j) {
                if (j != k) {
                    residual -= A[k][j] * gamma[j];
                }
            }
            double next_val = std::max(0.0, residual / A[k][k]);
            if (!std::isfinite(next_val)) {
                next_val = 0.0;
            }
            max_delta = std::max(max_delta, std::abs(next_val - gamma[k]));
            gamma[k] = next_val;
        }
        if (max_delta <= 1e-12) {
            break;
        }
    }
}

Vec6 solve_lawson_hanson_nnls(const Mat6 &A, const Vec6 &b) {
    Vec6 gamma{};
    std::array<bool, NNLSSurrogate::kNumFeatures> passive{};

    double b_scale = 1.0;
    for (double v : b) {
        if (std::isfinite(v)) {
            b_scale = std::max(b_scale, std::abs(v));
        }
    }
    const double grad_tol = 1e-10 * b_scale;

    for (int outer = 0; outer < 50; ++outer) {
        int best_k = -1;
        double best_w = grad_tol;
        for (int k = 0; k < NNLSSurrogate::kNumFeatures; ++k) {
            if (passive[k]) {
                continue;
            }
            double w_k = b[k];
            for (int j = 0; j < NNLSSurrogate::kNumFeatures; ++j) {
                w_k -= A[k][j] * gamma[j];
            }
            if (std::isfinite(w_k) && w_k > best_w) {
                best_w = w_k;
                best_k = k;
            }
        }
        if (best_k < 0) {
            break;
        }

        passive[best_k] = true;
        for (int inner = 0; inner < 50; ++inner) {
            Vec6 z{};
            if (!solve_passive_subsystem(A, b, passive, z)) {
                solve_nnls_coordinate_descent(A, b, gamma);
                return gamma;
            }

            bool all_positive = true;
            for (int k = 0; k < NNLSSurrogate::kNumFeatures; ++k) {
                if (passive[k] && z[k] <= 0.0) {
                    all_positive = false;
                    break;
                }
            }
            if (all_positive) {
                gamma = z;
                break;
            }

            double alpha = 1.0;
            for (int k = 0; k < NNLSSurrogate::kNumFeatures; ++k) {
                if (passive[k] && z[k] <= 0.0) {
                    const double denom = gamma[k] - z[k];
                    const double ratio = (denom > 0.0) ? (gamma[k] / denom) : 0.0;
                    alpha = std::min(alpha, std::clamp(ratio, 0.0, 1.0));
                }
            }
            if (alpha <= 0.0) {
                solve_nnls_coordinate_descent(A, b, gamma);
                return gamma;
            }

            bool removed_any = false;
            for (int k = 0; k < NNLSSurrogate::kNumFeatures; ++k) {
                if (passive[k]) {
                    gamma[k] = std::max(0.0, gamma[k] + alpha * (z[k] - gamma[k]));
                    if (gamma[k] <= 1e-15) {
                        gamma[k] = 0.0;
                        passive[k] = false;
                        removed_any = true;
                    }
                } else {
                    gamma[k] = 0.0;
                }
            }
            if (!removed_any) {
                int worst_k = -1;
                double min_z = 0.0;
                for (int k = 0; k < NNLSSurrogate::kNumFeatures; ++k) {
                    if (passive[k] && z[k] <= min_z) {
                        min_z = z[k];
                        worst_k = k;
                    }
                }
                if (worst_k >= 0) {
                    gamma[worst_k] = 0.0;
                    passive[worst_k] = false;
                } else {
                    break;
                }
            }
        }
    }
    return gamma;
}

}  // namespace

NNLSSurrogate::NNLSSurrogate(const HardwareProfile &hw)
    : prior_weights_(compute_roofline_prior(hw)),
      weights_(prior_weights_) {
}

NNLSSurrogate::FeatureVec NNLSSurrogate::compute_roofline_prior(const HardwareProfile &hw) {
    const double peak_gflops =
        (std::isfinite(hw.memory_system.peak_fp32_gflops) && hw.memory_system.peak_fp32_gflops > 1.0) ?
            hw.memory_system.peak_fp32_gflops :
            1.0;
    const double dram_bw_gbps =
        (std::isfinite(hw.memory_system.sustained_dram_bw_gbps) && hw.memory_system.sustained_dram_bw_gbps > 1.0) ?
            hw.memory_system.sustained_dram_bw_gbps :
            1.0;
    const double l1_bw_gbps = std::max(dram_bw_gbps * 8.0, 256.0);
    const double l2_bw_gbps = std::max(dram_bw_gbps * 3.0, 128.0);

    FeatureVec prior{};
    prior[0] = 1e9 / peak_gflops;   // ns per GFLOP
    prior[1] = 1e9 / l1_bw_gbps;    // ns per GB (L1)
    prior[2] = 1e9 / l2_bw_gbps;    // ns per GB (L2)
    prior[3] = 1e9 / dram_bw_gbps;  // ns per GB (DRAM / host<->device)
    prior[4] = 2.0e6;               // ns per 1e3 tasks/allocs (2 us each)
    prior[5] = 2.5e6;               // ns per 1e6 scalar/gather ops (2.5 ns each)
    return prior;
}

NNLSSurrogate::FeatureVec NNLSSurrogate::extract_features(const FuncScheduleSpec &spec,
                                                          const FuncNode &node,
                                                          const FuncProfileMetrics *metrics,
                                                          const HardwareProfile &hw) {
    FeatureVec x{};
    const int64_t root_pts_i64 = std::max<int64_t>(1, node.estimated_root_points);
    const double root_pts = static_cast<double>(root_pts_i64);

    double ops_per_pt = 0.0;
    double loads_per_pt = 0.0;
    double stores_per_pt = 0.0;
    double scatter_ops_per_pt = 0.0;
    for (size_t i = 0; i < node.stages.size(); ++i) {
        const auto &stage = node.stages[i];
        const double r_scale = stage_rvar_scale(stage, root_pts_i64);
        ops_per_pt += static_cast<double>(stage.ops.total_alu_ops()) * r_scale;
        loads_per_pt += static_cast<double>(stage.ops.loads) * r_scale;
        stores_per_pt += static_cast<double>(stage.ops.stores) * r_scale;
        const bool has_rfactor = (i < spec.stages.size()) && spec.stages[i].rfactor.enabled;
        if (stage.has_scatter_store && !has_rfactor) {
            scatter_ops_per_pt += r_scale;
        }
    }

    if (metrics != nullptr) {
        const double pts = (metrics->points_computed > 0) ?
                               static_cast<double>(metrics->points_computed) :
                               root_pts;
        x[0] = pts * ops_per_pt * 1e-9;

        const double total_gb = static_cast<double>(metrics->bytes_loaded + metrics->bytes_stored) * 1e-9;
        const double dev_copy_gb = static_cast<double>(metrics->device_copy_bytes) * 1e-9;
        classify_traffic_gb(spec, node, hw, total_gb, dev_copy_gb, x);

        x[4] = static_cast<double>(metrics->parallel_tasks + 4 * metrics->num_allocs) * 1e-3;
        x[5] = static_cast<double>(metrics->scalar_loads + metrics->scalar_stores +
                                   4 * (metrics->gathers + metrics->scatters)) *
               1e-6;
        return x;
    }

    // Analytical feature prediction for unmeasured candidate mutations.
    int64_t halo_x = 0;
    int64_t halo_y = 0;
    double gather_ops_per_pt = 0.0;
    for (const auto &edge : node.incoming_edges) {
        if (!edge.stencil_span_per_dim.empty()) {
            halo_x = std::max<int64_t>(halo_x, edge.stencil_span_per_dim[0] - 1);
        }
        if (edge.stencil_span_per_dim.size() >= 2) {
            halo_y = std::max<int64_t>(halo_y, edge.stencil_span_per_dim[1] - 1);
        }
        if (edge.has_data_dependent_gather) {
            gather_ops_per_pt += 1.0;
        }
    }

    const double tx = static_cast<double>(std::max(1, spec.tile_x));
    const double ty = static_cast<double>(std::max(1, spec.tile_y));
    const double fanout = static_cast<double>(std::max<size_t>(1, node.consumers.size()));

    double recompute = 1.0;
    if (spec.placement == PlacementKind::ComputeInline) {
        recompute = fanout * static_cast<double>((1 + halo_x) * (1 + halo_y));
    } else if (spec.placement == PlacementKind::StoreAtComputeAt) {
        recompute = fanout * ((tx + static_cast<double>(halo_x)) / tx);
    } else if (spec.placement == PlacementKind::ComputeAt) {
        recompute = fanout * ((tx + static_cast<double>(halo_x)) / tx) *
                    ((ty + static_cast<double>(halo_y)) / ty);
    }

    const double pts = root_pts * recompute;
    x[0] = pts * ops_per_pt * 1e-9;

    const double bpp = static_cast<double>(std::max(1, node.bytes_per_point));
    if (loads_per_pt + stores_per_pt <= 0.0) {
        loads_per_pt = node.producers.empty() ? 0.0 : 1.0;
        stores_per_pt = 1.0;
    }
    const double eff_stores_per_pt = (spec.placement == PlacementKind::ComputeInline) ? 0.0 : stores_per_pt;
    const double total_gb = pts * (loads_per_pt + eff_stores_per_pt) * bpp * 1e-9;
    classify_traffic_gb(spec, node, hw, total_gb, 0.0, x);

    bool has_parallel = false;
    bool has_vectorize = (spec.placement == PlacementKind::ComputeInline);
    for (const auto &st : spec.stages) {
        for (const auto &b : st.bindings) {
            if (b.annotation == LoopAnnotation::Parallel || b.annotation == LoopAnnotation::GPUBlock) {
                has_parallel = true;
            }
            if (b.annotation == LoopAnnotation::Vectorize || b.annotation == LoopAnnotation::GPULane ||
                (hw.gpu.present && b.annotation == LoopAnnotation::GPUThread)) {
                has_vectorize = true;
            }
        }
    }

    const double num_tiles = std::max(1.0, std::ceil(root_pts / (tx * ty)));
    const double eff_threads = static_cast<double>(std::max(1, hw.core_topology.effective_threads()));
    const double est_tasks =
        (spec.placement == PlacementKind::ComputeRoot && has_parallel) ?
            std::min(num_tiles, hw.gpu.present ? 4096.0 : eff_threads * 16.0) :
            0.0;

    double est_allocs = 0.0;
    if (spec.placement == PlacementKind::ComputeRoot) {
        est_allocs = node.is_output ? 0.0 : 1.0;
    } else if (spec.placement != PlacementKind::ComputeInline) {
        const bool on_fast_mem = (spec.memory_type == MemoryType::Stack ||
                                  spec.memory_type == MemoryType::Register ||
                                  spec.memory_type == MemoryType::GPUShared);
        if (!on_fast_mem) {
            est_allocs = spec.hoist_storage ? eff_threads : num_tiles;
        }
    }
    x[4] = (est_tasks + 4.0 * est_allocs) * 1e-3;

    const double scalar_ops_per_pt = has_vectorize ? 0.0 : (loads_per_pt + eff_stores_per_pt);
    x[5] = pts * (scalar_ops_per_pt + 4.0 * (gather_ops_per_pt + scatter_ops_per_pt)) * 1e-6;
    return x;
}

void NNLSSurrogate::add_observation(const FeatureVec &x, double measured_time_ns) {
    if (!std::isfinite(measured_time_ns) || measured_time_ns < 0.0) {
        return;
    }
    FeatureVec clean_x{};
    for (int k = 0; k < kNumFeatures; ++k) {
        if (!std::isfinite(x[k])) {
            return;
        }
        clean_x[k] = std::max(0.0, x[k]);
    }
    samples_x_.push_back(clean_x);
    samples_y_ns_.push_back(measured_time_ns);
}

void NNLSSurrogate::fit(double ridge_lambda) {
    if (samples_x_.empty()) {
        weights_ = prior_weights_;
        return;
    }

    const double lambda = std::isfinite(ridge_lambda) ? std::max(0.0, ridge_lambda) : 1.0;

    // Solve in dimensionless prior-scaled coordinates gamma_k = beta_k / beta_{0,k},
    // normalized by the dataset-wide RMS of prior_pred_ns so features remain
    // linearly independent (avoiding per-row simplex sum == 1 collinearity)
    // while keeping conditioning invariant to pipeline runtime scale.
    double sum_sq_prior_ns = 0.0;
    size_t valid_rows = 0;
    for (size_t i = 0; i < samples_x_.size(); ++i) {
        double prior_pred_ns = 0.0;
        for (int k = 0; k < kNumFeatures; ++k) {
            prior_pred_ns += samples_x_[i][k] * std::max(1e-6, prior_weights_[k]);
        }
        if (prior_pred_ns > 1e-15 && std::isfinite(prior_pred_ns)) {
            sum_sq_prior_ns += prior_pred_ns * prior_pred_ns;
            ++valid_rows;
        }
    }
    if (valid_rows == 0) {
        weights_ = prior_weights_;
        return;
    }
    const double rms_prior_ns = std::sqrt(sum_sq_prior_ns / static_cast<double>(valid_rows));
    const double inv_scale = 1.0 / std::max(1e-15, rms_prior_ns);

    Mat6 A{};
    Vec6 b{};
    for (int k = 0; k < kNumFeatures; ++k) {
        A[k][k] = lambda;
        b[k] = lambda;
    }

    for (size_t i = 0; i < samples_x_.size(); ++i) {
        Vec6 x_scaled{};
        double prior_pred_ns = 0.0;
        for (int k = 0; k < kNumFeatures; ++k) {
            x_scaled[k] = samples_x_[i][k] * std::max(1e-6, prior_weights_[k]);
            prior_pred_ns += x_scaled[k];
        }
        if (prior_pred_ns <= 1e-15 || !std::isfinite(prior_pred_ns)) {
            continue;
        }

        const double y_scaled = samples_y_ns_[i] * inv_scale;
        for (int k = 0; k < kNumFeatures; ++k) {
            x_scaled[k] *= inv_scale;
        }
        for (int r = 0; r < kNumFeatures; ++r) {
            b[r] += x_scaled[r] * y_scaled;
            for (int c = 0; c < kNumFeatures; ++c) {
                A[r][c] += x_scaled[r] * x_scaled[c];
            }
        }
    }

    const Vec6 gamma = solve_lawson_hanson_nnls(A, b);
    FeatureVec fitted{};
    for (int k = 0; k < kNumFeatures; ++k) {
        const double w = gamma[k] * prior_weights_[k];
        if (!std::isfinite(w)) {
            weights_ = prior_weights_;
            return;
        }
        fitted[k] = std::max(0.0, w);
    }
    weights_ = fitted;
}

double NNLSSurrogate::predict_ns(const FeatureVec &x) const {
    double pred = 0.0;
    for (int k = 0; k < kNumFeatures; ++k) {
        if (std::isfinite(x[k]) && std::isfinite(weights_[k])) {
            pred += std::max(0.0, x[k]) * std::max(0.0, weights_[k]);
        }
    }
    return std::isfinite(pred) ? std::max(0.0, pred) : 0.0;
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
