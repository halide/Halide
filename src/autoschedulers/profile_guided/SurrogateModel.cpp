#include "SurrogateModel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {
namespace {

using Vec6 = SurrogateModel::FeatureVec;
using Mat6 = std::array<Vec6, SurrogateModel::kNumFeatures>;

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
                             const std::array<bool, SurrogateModel::kNumFeatures> &passive,
                             Vec6 &z_out) {
    z_out.fill(0.0);
    std::array<int, SurrogateModel::kNumFeatures> idx{};
    int m = 0;
    double max_diag = 0.0;
    for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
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
        for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
            if (A[k][k] <= 1e-15 || !std::isfinite(A[k][k])) {
                gamma[k] = 0.0;
                continue;
            }
            double residual = b[k];
            for (int j = 0; j < SurrogateModel::kNumFeatures; ++j) {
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
    std::array<bool, SurrogateModel::kNumFeatures> passive{};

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
        for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
            if (passive[k]) {
                continue;
            }
            double w_k = b[k];
            for (int j = 0; j < SurrogateModel::kNumFeatures; ++j) {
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
            for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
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
            for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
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
            for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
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
                for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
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

SurrogateModel::SurrogateModel(const HardwareProfile &hw)
    : prior_weights_(compute_roofline_prior(hw)),
      weights_(prior_weights_) {
}

SurrogateModel::FeatureVec SurrogateModel::compute_roofline_prior(const HardwareProfile &hw) {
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

SurrogateModel::FeatureVec SurrogateModel::extract_features(const FuncScheduleSpec &spec,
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

SurrogateModel::NumericCoords4D SurrogateModel::extract_numeric_coords(const FuncScheduleSpec &spec) {
    const double lx = std::log2(static_cast<double>(std::max(1, spec.tile_x)));
    const double ly = std::log2(static_cast<double>(std::max(1, spec.tile_y)));
    const double lu = std::log2(static_cast<double>(std::max(1, spec.unroll_factor)));
    double depth = 0.0;
    switch (spec.placement) {
    case PlacementKind::ComputeRoot:
        depth = 0.0;
        break;
    case PlacementKind::ComputeAt:
        depth = 1.0;
        break;
    case PlacementKind::StoreAtComputeAt:
        depth = 2.0;
        break;
    case PlacementKind::ComputeInline:
        depth = 3.0;
        break;
    }
    return {lx, ly, lu, depth};
}

void SurrogateModel::add_observation(const FeatureVec &x,
                                     double measured_time_ns,
                                     const std::string &func_name,
                                     const NumericCoords4D *coords) {
    if (!std::isfinite(measured_time_ns) || measured_time_ns < 0.0) {
        return;
    }
    StageObservation obs;
    for (int k = 0; k < kNumFeatures; ++k) {
        if (!std::isfinite(x[k])) {
            return;
        }
        obs.x[k] = std::max(0.0, x[k]);
    }
    obs.y_ns = measured_time_ns;
    obs.func_name = func_name;
    if (coords != nullptr) {
        obs.coords4d = *coords;
        obs.has_coords = true;
    }
    observations_.push_back(std::move(obs));
}

size_t SurrogateModel::num_func_observations(const std::string &func_name) const {
    if (func_name.empty()) {
        return 0;
    }
    size_t cnt = 0;
    for (const auto &obs : observations_) {
        if (obs.func_name == func_name && obs.has_coords && obs.y_ns > 0.0) {
            ++cnt;
        }
    }
    return cnt;
}

void SurrogateModel::fit(double ridge_lambda, SurrogateMode mode) {
    active_mode_ = mode;
    if (observations_.empty()) {
        weights_ = prior_weights_;
        return;
    }

    const double base_lambda = std::isfinite(ridge_lambda) ? std::max(0.0, ridge_lambda) : 1.0;

    double sum_sq_y = 0.0;
    size_t valid_rows = 0;
    for (const auto &obs : observations_) {
        double prior_pred = 0.0;
        for (int k = 0; k < kNumFeatures; ++k) {
            prior_pred += obs.x[k] * std::max(1e-6, prior_weights_[k]);
        }
        if (prior_pred > 1e-15 && std::isfinite(prior_pred) && obs.y_ns > 0.0) {
            sum_sq_y += obs.y_ns * obs.y_ns;
            ++valid_rows;
        }
    }
    if (valid_rows == 0) {
        weights_ = prior_weights_;
        return;
    }

    // Sample-adaptive regularization: lambda(N) = lambda_0 / max(1, N / 8).
    const double eff_lambda = base_lambda / std::max(1.0, static_cast<double>(valid_rows) / 8.0);
    const double rms_y = std::sqrt(sum_sq_y / static_cast<double>(valid_rows));
    const double y_floor = std::max(100.0, 0.02 * rms_y);

    // Helper: solve weighted scale-invariant NNLS in dimensionless gamma_k = beta_k / beta_{0,k}
    // with relative-error weights w_i = 1 / max(y_floor, y_i)^2.
    // When `use_roofline_max == true`, only the dominant overlapped subsystem m*(i) in {0..3}
    // under `cur_gamma` is active on row i (with sync x[4] and gather x[5] remaining additive).
    auto solve_weighted_step = [&](const Vec6 &cur_gamma, bool use_roofline_max) -> Vec6 {
        Mat6 A{};
        Vec6 b{};
        for (int k = 0; k < kNumFeatures; ++k) {
            A[k][k] = eff_lambda;
            b[k] = eff_lambda;
        }

        for (const auto &obs : observations_) {
            if (obs.y_ns <= 0.0) {
                continue;
            }
            Vec6 x_dimless{};
            double prior_sum = 0.0;
            for (int k = 0; k < kNumFeatures; ++k) {
                x_dimless[k] = obs.x[k] * std::max(1e-6, prior_weights_[k]);
                prior_sum += x_dimless[k];
            }
            if (prior_sum <= 1e-15 || !std::isfinite(prior_sum)) {
                continue;
            }

            if (use_roofline_max) {
                int dom_m = 0;
                double dom_val = -1.0;
                for (int m = 0; m < 4; ++m) {
                    double v = x_dimless[m] * std::max(1e-3, cur_gamma[m]);
                    if (v > dom_val) {
                        dom_val = v;
                        dom_m = m;
                    }
                }
                for (int m = 0; m < 4; ++m) {
                    if (m != dom_m) {
                        x_dimless[m] = 0.0;
                    }
                }
            }

            const double inv_y = 1.0 / std::max(y_floor, obs.y_ns);
            const double y_rel = obs.y_ns * inv_y;
            for (int k = 0; k < kNumFeatures; ++k) {
                x_dimless[k] *= inv_y;
            }
            for (int r = 0; r < kNumFeatures; ++r) {
                b[r] += x_dimless[r] * y_rel;
                for (int c = 0; c < kNumFeatures; ++c) {
                    A[r][c] += x_dimless[r] * x_dimless[c];
                }
            }
        }
        return solve_lawson_hanson_nnls(A, b);
    };

    const bool use_max_model = (mode == SurrogateMode::RooflineMax || mode == SurrogateMode::Hybrid);
    Vec6 gamma{};
    gamma.fill(1.0);

    if (use_max_model) {
        // Alternating active-bottleneck assignment + convex NNLS (converges in <= 6 steps).
        for (int iter = 0; iter < 6; ++iter) {
            Vec6 next_gamma = solve_weighted_step(gamma, /*use_roofline_max=*/true);
            double max_diff = 0.0;
            for (int k = 0; k < kNumFeatures; ++k) {
                max_diff = std::max(max_diff, std::abs(next_gamma[k] - gamma[k]));
            }
            gamma = next_gamma;
            if (max_diff < 1e-6) {
                break;
            }
        }
    } else {
        gamma = solve_weighted_step(gamma, /*use_roofline_max=*/false);
    }

    // Optional Pairwise Ranking Hinge refinement over within-same-Func candidate pairs.
    if (mode == SurrogateMode::PairwiseRank || mode == SurrogateMode::Hybrid) {
        struct ObsPair {
            Vec6 delta_dimless{};  // Normalized (x_slow - x_fast) / (y_slow - y_fast)
        };
        std::vector<ObsPair> pairs;
        const size_t n_obs = observations_.size();
        for (size_t i = 0; i < n_obs && pairs.size() < 256; ++i) {
            if (observations_[i].func_name.empty() || observations_[i].y_ns <= 0.0) {
                continue;
            }
            for (size_t j = i + 1; j < n_obs && pairs.size() < 256; ++j) {
                if (observations_[j].func_name != observations_[i].func_name ||
                    observations_[j].y_ns <= 0.0) {
                    continue;
                }
                const double yi = observations_[i].y_ns;
                const double yj = observations_[j].y_ns;
                const double gap = std::abs(yj - yi);
                if (gap <= 0.05 * std::max({y_floor, yi, yj})) {
                    continue;  // Ignore indistinguishable measurement-noise ties.
                }
                const auto &fast = (yi < yj) ? observations_[i] : observations_[j];
                const auto &slow = (yi < yj) ? observations_[j] : observations_[i];

                ObsPair pr;
                double norm_sq = 0.0;
                for (int k = 0; k < kNumFeatures; ++k) {
                    double dx = (slow.x[k] - fast.x[k]) * std::max(1e-6, prior_weights_[k]) / gap;
                    if (use_max_model && k < 4) {
                        // Project max-bottleneck subgradient difference.
                        int dom_slow = 0, dom_fast = 0;
                        double vs = -1.0, vf = -1.0;
                        for (int m = 0; m < 4; ++m) {
                            double cs = slow.x[m] * prior_weights_[m] * std::max(1e-3, gamma[m]);
                            double cf = fast.x[m] * prior_weights_[m] * std::max(1e-3, gamma[m]);
                            if (cs > vs) {
                                vs = cs;
                                dom_slow = m;
                            }
                            if (cf > vf) {
                                vf = cf;
                                dom_fast = m;
                            }
                        }
                        double term_s = (k == dom_slow) ? slow.x[k] : 0.0;
                        double term_f = (k == dom_fast) ? fast.x[k] : 0.0;
                        dx = (term_s - term_f) * std::max(1e-6, prior_weights_[k]) / gap;
                    }
                    pr.delta_dimless[k] = dx;
                    norm_sq += dx * dx;
                }
                if (norm_sq > 1e-18 && std::isfinite(norm_sq)) {
                    pairs.push_back(pr);
                }
            }
        }

        if (!pairs.empty()) {
            const Vec6 anchor_gamma = gamma;
            const double inv_pairs = 1.0 / static_cast<double>(pairs.size());
            const double reg_anchor = std::max(0.25, eff_lambda);
            for (int step = 0; step < 30; ++step) {
                Vec6 grad{};
                double diag_lip = reg_anchor * 2.0;
                for (int k = 0; k < kNumFeatures; ++k) {
                    grad[k] = 2.0 * reg_anchor * (gamma[k] - anchor_gamma[k]);
                }
                for (const ObsPair &pr : pairs) {
                    double margin = 0.0;
                    double row_norm = 0.0;
                    for (int k = 0; k < kNumFeatures; ++k) {
                        margin += pr.delta_dimless[k] * gamma[k];
                        row_norm += pr.delta_dimless[k] * pr.delta_dimless[k];
                    }
                    if (margin < 1.0) {
                        const double resid = margin - 1.0;  // negative
                        for (int k = 0; k < kNumFeatures; ++k) {
                            grad[k] += 2.0 * inv_pairs * resid * pr.delta_dimless[k];
                        }
                        diag_lip += 2.0 * inv_pairs * row_norm;
                    }
                }
                const double lr = 0.5 / std::max(1.0, diag_lip);
                for (int k = 0; k < kNumFeatures; ++k) {
                    double next_g = std::max(0.0, gamma[k] - lr * grad[k]);
                    if (std::isfinite(next_g)) {
                        gamma[k] = next_g;
                    }
                }
            }
        }
    }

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

double SurrogateModel::predict_ns(const FeatureVec &x) const {
    const bool use_max_model =
        (active_mode_ == SurrogateMode::RooflineMax || active_mode_ == SurrogateMode::Hybrid);
    if (use_max_model) {
        double max_pipe = 0.0;
        for (int m = 0; m < 4; ++m) {
            if (std::isfinite(x[m]) && std::isfinite(weights_[m])) {
                max_pipe = std::max(max_pipe, std::max(0.0, x[m]) * std::max(0.0, weights_[m]));
            }
        }
        double overhead = 0.0;
        for (int k = 4; k < kNumFeatures; ++k) {
            if (std::isfinite(x[k]) && std::isfinite(weights_[k])) {
                overhead += std::max(0.0, x[k]) * std::max(0.0, weights_[k]);
            }
        }
        const double pred = max_pipe + overhead;
        return std::isfinite(pred) ? std::max(0.0, pred) : 0.0;
    }

    double pred = 0.0;
    for (int k = 0; k < kNumFeatures; ++k) {
        if (std::isfinite(x[k]) && std::isfinite(weights_[k])) {
            pred += std::max(0.0, x[k]) * std::max(0.0, weights_[k]);
        }
    }
    return std::isfinite(pred) ? std::max(0.0, pred) : 0.0;
}

double SurrogateModel::predict_func_candidate_score_ns(const std::string &func_name,
                                                       const FuncScheduleSpec &spec,
                                                       const FeatureVec &x) const {
    const double base_mean_ns = predict_ns(x);
    if (active_mode_ != SurrogateMode::Hybrid || func_name.empty()) {
        return base_mean_ns;
    }

    // Collect up to kMaxGP = 28 most recent distinct 4D observations for `func_name`.
    constexpr size_t kMaxGP = 28;
    struct GPPoint {
        NumericCoords4D z{};
        double y_ns = 0.0;
        double residual_ns = 0.0;
    };
    std::vector<GPPoint> pts;
    pts.reserve(kMaxGP);
    double best_obs_ns = std::numeric_limits<double>::infinity();

    for (auto it = observations_.rbegin(); it != observations_.rend() && pts.size() < kMaxGP; ++it) {
        if (it->func_name != func_name || !it->has_coords || it->y_ns <= 0.0) {
            continue;
        }
        bool duplicate = false;
        for (const auto &existing : pts) {
            double d2 = 0.0;
            for (int d = 0; d < 4; ++d) {
                double diff = existing.z[d] - it->coords4d[d];
                d2 += diff * diff;
            }
            if (d2 < 1e-8) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        const double prior_mu = predict_ns(it->x);
        pts.push_back(GPPoint{it->coords4d, it->y_ns, it->y_ns - prior_mu});
        best_obs_ns = std::min(best_obs_ns, it->y_ns);
    }

    if (pts.size() < 4 || !std::isfinite(best_obs_ns)) {
        return base_mean_ns;
    }

    const size_t n = pts.size();
    double var_sum = 0.0;
    for (const auto &pt : pts) {
        var_sum += pt.residual_ns * pt.residual_ns;
    }
    const double sigma_f = std::max(0.10 * best_obs_ns, std::sqrt(var_sum / static_cast<double>(n)));
    const double sigma_f2 = sigma_f * sigma_f;
    const double noise_var = std::max(1e-6, 0.02 * sigma_f2);
    constexpr double kLengthScale = 1.75;  // ~3.3x tile factor correlation radius in log2 space
    const double sqrt5 = std::sqrt(5.0);

    auto matern52 = [&](const NumericCoords4D &a, const NumericCoords4D &b) -> double {
        double d2 = 0.0;
        for (int d = 0; d < 4; ++d) {
            double diff = (a[d] - b[d]) / kLengthScale;
            d2 += diff * diff;
        }
        const double r = std::sqrt(d2);
        const double s = sqrt5 * r;
        return sigma_f2 * (1.0 + s + (5.0 / 3.0) * d2) * std::exp(-s);
    };

    // Exact Cholesky factorization L * L^T = K + noise_var * I (n <= 28 -> < 0.05 ms).
    std::array<std::array<double, kMaxGP>, kMaxGP> L{};
    for (size_t i = 0; i < n; ++i) {
        for (size_t j = 0; j <= i; ++j) {
            double sum = matern52(pts[i].z, pts[j].z);
            if (i == j) {
                sum += noise_var;
            }
            for (size_t k = 0; k < j; ++k) {
                sum -= L[i][k] * L[j][k];
            }
            if (i == j) {
                if (sum <= 1e-12 || !std::isfinite(sum)) {
                    return base_mean_ns;
                }
                L[i][j] = std::sqrt(sum);
            } else {
                L[i][j] = sum / L[j][j];
            }
        }
    }

    // Solve L * u = r and L^T * alpha = u for GP posterior mean.
    std::array<double, kMaxGP> u{};
    std::array<double, kMaxGP> alpha{};
    for (size_t i = 0; i < n; ++i) {
        double sum = pts[i].residual_ns;
        for (size_t k = 0; k < i; ++k) {
            sum -= L[i][k] * u[k];
        }
        u[i] = sum / L[i][i];
    }
    for (int i = static_cast<int>(n) - 1; i >= 0; --i) {
        double sum = u[static_cast<size_t>(i)];
        for (size_t k = static_cast<size_t>(i) + 1; k < n; ++k) {
            sum -= L[k][static_cast<size_t>(i)] * alpha[k];
        }
        alpha[static_cast<size_t>(i)] = sum / L[static_cast<size_t>(i)][static_cast<size_t>(i)];
    }

    const NumericCoords4D z_cand = extract_numeric_coords(spec);
    std::array<double, kMaxGP> k_star{};
    double mu_post = base_mean_ns;
    for (size_t i = 0; i < n; ++i) {
        k_star[i] = matern52(z_cand, pts[i].z);
        mu_post += k_star[i] * alpha[i];
    }

    // Solve L * v = k_star for posterior variance sigma_post^2 = sigma_f^2 - ||v||_2^2.
    std::array<double, kMaxGP> v{};
    double v_norm2 = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double sum = k_star[i];
        for (size_t k = 0; k < i; ++k) {
            sum -= L[i][k] * v[k];
        }
        v[i] = sum / L[i][i];
        v_norm2 += v[i] * v[i];
    }
    const double var_post = std::max(0.0, sigma_f2 - v_norm2);
    const double sigma_post = std::sqrt(var_post);
    if (!std::isfinite(mu_post) || !std::isfinite(sigma_post)) {
        return base_mean_ns;
    }

    // Closed-form Expected Improvement (minimization: improvement = max(0, best_obs_ns - T)).
    double ei_ns = 0.0;
    if (sigma_post > 1e-6) {
        const double z_score = (best_obs_ns - mu_post) / sigma_post;
        const double pdf = 0.3989422804014327 * std::exp(-0.5 * z_score * z_score);
        const double cdf = 0.5 * (1.0 + std::erf(z_score * 0.7071067811865475));
        ei_ns = (best_obs_ns - mu_post) * cdf + sigma_post * pdf;
    } else {
        ei_ns = std::max(0.0, best_obs_ns - mu_post);
    }

    // Return effective optimistic acquisition score (lower is better: best_obs - EI, or mu_post when EI ~ 0).
    return (ei_ns > 1e-3) ? (best_obs_ns - ei_ns) : std::max(0.0, mu_post);
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
