#include "search/Surrogate.h"

#include "estimates/Footprint.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

using Vec6 = SurrogateModel::FeatureVec;
using Mat6 = std::array<Vec6, SurrogateModel::kNumFeatures>;
using PassiveSet = std::array<bool, SurrogateModel::kNumFeatures>;

constexpr size_t kMaxGPPoints = 28;
constexpr double kGPLengthScale = 1.75;  // ~3.3x tile-factor correlation radius in log2 space

struct StageOpRates {
    double ops_per_pt = 0.0;
    double loads_per_pt = 0.0;
    double stores_per_pt = 0.0;
    double scatter_ops_per_pt = 0.0;
};

struct GPPoint {
    SurrogateModel::NumericCoords4D z{};
    double y_ns = 0.0;
    double residual_ns = 0.0;
};

struct GPCholeskyModel {
    std::array<std::array<double, kMaxGPPoints>, kMaxGPPoints> L{};
    std::array<double, kMaxGPPoints> alpha{};
    double sigma_f2 = 0.0;
};

// Computes the per-root-point RDom work multiplier for `stage`, normalizing scatter/histogram
// update stages by `stage_pure_volume / root_points`. Pure function; no side effects.
double stage_rvar_scale(const StageAnalysis &stage, int64_t root_points) {
    if (stage.rvars.empty()) {
        return 1.0;
    }
    double rvar_vol = 1.0;
    for (const auto &rv : stage.rvars) {
        rvar_vol *= static_cast<double>((std::max)(int64_t{1}, rv.extent_est));
    }
    if (stage.has_scatter_store) {
        double pure_vol = 1.0;
        for (const auto &pd : stage.pure_dims) {
            pure_vol *= static_cast<double>((std::max)(int64_t{1}, pd.extent_est));
        }
        return (pure_vol * rvar_vol) / static_cast<double>((std::max)(int64_t{1}, root_points));
    }
    return rvar_vol;
}

// Partitions `total_bytes` of load/store traffic into L1 (`x[1]`), L2 (`x[2]`), and DRAM (`x[3]`)
// buckets based on `spec.placement` and cache capacity, and adds `dev_copy_bytes` to `x[3]`.
// Mutates `x[1..3]` in place.
void classify_traffic_bytes(const FuncScheduleSpec &spec,
                            const FuncNode &node,
                            const HardwareProfile &hw,
                            double total_bytes,
                            double dev_copy_bytes,
                            Vec6 &x,
                            const EvaluatedFuncState *eval_state = nullptr) {
    const uint64_t l1_cap = (std::max)(uint64_t{1024}, hw.cache_hierarchy.l1d_bytes_per_core);
    const uint64_t l2_cap = (std::max)(l1_cap, hw.cache_hierarchy.l2_bytes_per_core);
    x[3] += dev_copy_bytes;
    if (total_bytes <= 0.0) {
        return;
    }

    if (spec.placement == PlacementKind::ComputeRoot) {
        const double root_bytes = static_cast<double>((std::max)(int64_t{1}, node.estimated_root_bytes));
        if (root_bytes <= static_cast<double>(l1_cap)) {
            x[1] += 0.8 * total_bytes;
            x[2] += 0.2 * total_bytes;
            return;
        }
        if (root_bytes <= static_cast<double>(l2_cap)) {
            x[1] += 0.2 * total_bytes;
            x[2] += 0.8 * total_bytes;
            return;
        }
        const double dram_frac = std::clamp(1.0 - static_cast<double>(l2_cap) / root_bytes, 0.5, 0.95);
        x[2] += (1.0 - dram_frac) * total_bytes;
        x[3] += dram_frac * total_bytes;
        return;
    }

    if (spec.placement == PlacementKind::StoreAtComputeAt) {
        const uint64_t ring_bytes =
            spec.est_l2_bytes > 0 ?
                spec.est_l2_bytes :
                (eval_state != nullptr ? eval_state->store_box_bytes : 0ULL);
        if (ring_bytes > l2_cap) {
            const double dram_frac = std::clamp(
                1.0 - static_cast<double>(l2_cap) / static_cast<double>(ring_bytes), 0.2, 0.8);
            x[1] += 0.3 * (1.0 - dram_frac) * total_bytes;
            x[2] += 0.7 * (1.0 - dram_frac) * total_bytes;
            x[3] += dram_frac * total_bytes;
            return;
        }
        const double l1_share =
            (spec.fold_storage.has_value() || (ring_bytes > 0 && ring_bytes <= l1_cap)) ? 0.6 : 0.4;
        x[1] += l1_share * total_bytes;
        x[2] += (1.0 - l1_share) * total_bytes;
        return;
    }

    const uint64_t tile_bytes =
        (spec.placement == PlacementKind::ComputeInline) ?
            0 :
            ((spec.est_l1_bytes > 0) ?
                 spec.est_l1_bytes :
                 ((eval_state != nullptr && eval_state->store_box_bytes > 0) ?
                      eval_state->store_box_bytes :
                      static_cast<uint64_t>((std::max)(1, spec.tile_x)) *
                          static_cast<uint64_t>((std::max)(1, spec.tile_y)) *
                          static_cast<uint64_t>((std::max)(1, node.bytes_per_point))));
    if (tile_bytes <= l1_cap) {
        x[1] += total_bytes;
    } else if (tile_bytes <= l2_cap) {
        x[2] += total_bytes;
    } else {
        x[2] += 0.5 * total_bytes;
        x[3] += 0.5 * total_bytes;
    }
}

// Solves the unconstrained normal-equation subsystem `A_P * z_P = b_P` over indices marked
// true in `passive` via Gaussian elimination with partial pivoting. Writes `z_out` and
// returns false if the passive subsystem is singular or non-finite.
bool solve_passive_subsystem(const Mat6 &A,
                             const Vec6 &b,
                             const PassiveSet &passive,
                             Vec6 &z_out) {
    z_out.fill(0.0);
    std::array<int, SurrogateModel::kNumFeatures> idx{};
    int m = 0;
    double max_diag = 0.0;
    for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
        if (passive[k]) {
            idx[m++] = k;
            max_diag = (std::max)(max_diag, std::abs(A[k][k]));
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

    const double pivot_tol = 1e-12 * (std::max)(1.0, max_diag);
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

// Projected Gauss-Seidel coordinate descent fallback for ill-conditioned NNLS systems.
// Mutates `gamma` in place while enforcing `gamma[k] >= 0`.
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
            double next_val = (std::max)(0.0, residual / A[k][k]);
            if (!std::isfinite(next_val)) {
                next_val = 0.0;
            }
            max_delta = (std::max)(max_delta, std::abs(next_val - gamma[k]));
            gamma[k] = next_val;
        }
        if (max_delta <= 1e-12) {
            break;
        }
    }
}

// Selects the inactive index `k` (`!passive[k]`) with the largest dual residual
// `w_k = b[k] - (A * gamma)[k]` exceeding `grad_tol`, or returns -1 when optimal.
int find_entering_nnls_index(const Mat6 &A,
                             const Vec6 &b,
                             const Vec6 &gamma,
                             const PassiveSet &passive,
                             double grad_tol) {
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
    return best_k;
}

// Advances `gamma` toward the passive-set solution `z` while maintaining `gamma >= 0` and
// deactivating zeroed passive variables. Sets `*done_inner = true` when the inner loop has
// converged; returns false when a degenerate step requires coordinate-descent fallback.
bool step_infeasible_passive_solution(const Vec6 &z,
                                      PassiveSet &passive,
                                      Vec6 &gamma,
                                      bool *done_inner) {
    bool all_positive = true;
    for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
        if (passive[k] && z[k] <= 0.0) {
            all_positive = false;
            break;
        }
    }
    if (all_positive) {
        gamma = z;
        *done_inner = true;
        return true;
    }

    double alpha = 1.0;
    for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
        if (passive[k] && z[k] <= 0.0) {
            const double denom = gamma[k] - z[k];
            const double ratio = (denom > 0.0) ? (gamma[k] / denom) : 0.0;
            alpha = (std::min)(alpha, std::clamp(ratio, 0.0, 1.0));
        }
    }
    if (alpha <= 0.0) {
        return false;
    }

    bool removed_any = false;
    for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
        if (!passive[k]) {
            gamma[k] = 0.0;
            continue;
        }
        gamma[k] = (std::max)(0.0, gamma[k] + alpha * (z[k] - gamma[k]));
        if (gamma[k] <= 1e-15) {
            gamma[k] = 0.0;
            passive[k] = false;
            removed_any = true;
        }
    }
    if (removed_any) {
        *done_inner = false;
        return true;
    }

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
        *done_inner = false;
        return true;
    }

    *done_inner = true;
    return true;
}

// Solves the 6x6 non-negative least-squares normal system `min_{gamma >= 0} 0.5 * gamma^T A gamma - b^T gamma`
// using the Lawson-Hanson active-set method with projected Gauss-Seidel fallback.
Vec6 solve_lawson_hanson_nnls(const Mat6 &A, const Vec6 &b) {
    Vec6 gamma{};
    PassiveSet passive{};

    double b_scale = 1.0;
    for (double v : b) {
        if (std::isfinite(v)) {
            b_scale = (std::max)(b_scale, std::abs(v));
        }
    }
    const double grad_tol = 1e-10 * b_scale;

    for (int outer = 0; outer < 50; ++outer) {
        const int best_k = find_entering_nnls_index(A, b, gamma, passive, grad_tol);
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
            bool done_inner = false;
            if (!step_infeasible_passive_solution(z, passive, gamma, &done_inner)) {
                solve_nnls_coordinate_descent(A, b, gamma);
                return gamma;
            }
            if (done_inner) {
                break;
            }
        }
    }
    return gamma;
}

// Aggregates per-root-point ALU, load, store, and unfactored scatter operation rates across
// all stages of `node`. Pure function; no side effects.
StageOpRates accumulate_stage_op_rates(const FuncScheduleSpec &spec,
                                       const FuncNode &node,
                                       int64_t root_pts_i64) {
    StageOpRates rates;
    for (size_t i = 0; i < node.stages.size(); ++i) {
        const auto &stage = node.stages[i];
        const double r_scale = stage_rvar_scale(stage, root_pts_i64);
        rates.ops_per_pt += static_cast<double>(stage.ops.total_alu_ops()) * r_scale;
        rates.loads_per_pt += static_cast<double>(stage.ops.loads) * r_scale;
        rates.stores_per_pt += static_cast<double>(stage.ops.stores) * r_scale;
        const bool has_rfactor = (i < spec.stages.size()) && spec.stages[i].rfactor.enabled;
        if (stage.has_scatter_store && !has_rfactor) {
            rates.scatter_ops_per_pt += r_scale;
        }
    }
    return rates;
}

bool has_measured_profile_counters(const FuncProfileMetrics &m) {
    return m.points_computed > 0 || m.bytes_loaded > 0 || m.bytes_stored > 0 ||
           m.parallel_tasks > 0 || m.scalar_loads > 0 || m.vector_loads > 0 ||
           m.scalar_stores > 0 || m.vector_stores > 0 || m.gathers > 0 || m.scatters > 0 ||
           m.device_copy_bytes > 0;
}

// Builds the 6D feature vector from empirical `Target::Profile` counters in `metrics` in raw
// `StageCostTerms` units: `[ops, l1_bytes, l2_bytes, dram_bytes, sync_events, scalar_gather_ops]`.
Vec6 extract_measured_features(const FuncScheduleSpec &spec,
                               const FuncNode &node,
                               const FuncProfileMetrics &metrics,
                               const HardwareProfile &hw,
                               const StageOpRates &rates,
                               double root_pts) {
    Vec6 x{};
    const double pts = (metrics.points_computed > 0) ?
                           static_cast<double>(metrics.points_computed) :
                           root_pts;
    x[0] = pts * rates.ops_per_pt;

    const double total_bytes = static_cast<double>(metrics.bytes_loaded + metrics.bytes_stored);
    const double dev_copy_bytes = static_cast<double>(metrics.device_copy_bytes);
    classify_traffic_bytes(spec, node, hw, total_bytes, dev_copy_bytes, x);

    x[4] = static_cast<double>(metrics.parallel_tasks + 4 * metrics.num_allocs);
    x[5] = static_cast<double>(metrics.scalar_loads + metrics.scalar_stores +
                               4 * (metrics.gathers + metrics.scatters));
    return x;
}

// Estimates the 6D feature vector analytically from static DAG bounds, stencil halos, and
// loop annotations in raw `StageCostTerms` units when empirical profile counters are unavailable.
Vec6 estimate_analytical_features(const FuncScheduleSpec &spec,
                                  const FuncNode &node,
                                  const HardwareProfile &hw,
                                  StageOpRates rates,
                                  double root_pts,
                                  const EvaluatedFuncState *eval_state) {
    Vec6 x{};
    int64_t halo_x = 0;
    int64_t halo_y = 0;
    double gather_ops_per_pt = 0.0;
    for (const auto &edge : node.incoming_edges) {
        if (!edge.stencil_span_per_dim.empty()) {
            halo_x = (std::max)(halo_x, edge.stencil_span_per_dim[0] - 1);
        }
        if (edge.stencil_span_per_dim.size() >= 2) {
            halo_y = (std::max)(halo_y, edge.stencil_span_per_dim[1] - 1);
        }
        if (edge.has_data_dependent_gather) {
            gather_ops_per_pt += 1.0;
        }
    }

    const double tx = static_cast<double>((std::max)(1, spec.tile_x));
    const double ty = static_cast<double>((std::max)(1, spec.tile_y));
    const double fanout = static_cast<double>((std::max)(size_t{1}, node.consumers.size()));

    double recompute = 1.0;
    if (eval_state != nullptr && eval_state->evaluation_multiplier > 0.0) {
        recompute = eval_state->evaluation_multiplier;
    } else if (spec.placement == PlacementKind::ComputeInline) {
        recompute = fanout * static_cast<double>((1 + halo_x) * (1 + halo_y));
    } else if (spec.placement == PlacementKind::StoreAtComputeAt) {
        recompute = fanout * ((tx + static_cast<double>(halo_x)) / tx);
    } else if (spec.placement == PlacementKind::ComputeAt) {
        recompute = fanout * ((tx + static_cast<double>(halo_x)) / tx) *
                    ((ty + static_cast<double>(halo_y)) / ty);
    }

    const double pts = root_pts * recompute;
    x[0] = pts * rates.ops_per_pt;

    const double bpp = static_cast<double>((std::max)(1, node.bytes_per_point));
    if (rates.loads_per_pt + rates.stores_per_pt <= 0.0) {
        rates.loads_per_pt = node.producers.empty() ? 0.0 : 1.0;
        rates.stores_per_pt = 1.0;
    }
    const double eff_stores_per_pt =
        (spec.placement == PlacementKind::ComputeInline) ? 0.0 : rates.stores_per_pt;
    const double total_bytes = pts * (rates.loads_per_pt + eff_stores_per_pt) * bpp;
    classify_traffic_bytes(spec, node, hw, total_bytes, 0.0, x, eval_state);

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

    const double num_tiles = (std::max)(1.0, std::ceil(root_pts / (tx * ty)));
    const double eff_threads = static_cast<double>((std::max)(1, hw.core_topology.effective_threads()));
    const double est_tasks =
        (spec.placement == PlacementKind::ComputeRoot && has_parallel) ?
            (std::min)(num_tiles, hw.gpu.present ? 4096.0 : eff_threads * 16.0) :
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
    x[4] = est_tasks + 4.0 * est_allocs;

    const double scalar_ops_per_pt = has_vectorize ? 0.0 : (rates.loads_per_pt + eff_stores_per_pt);
    x[5] = pts * (scalar_ops_per_pt + 4.0 * (gather_ops_per_pt + rates.scatter_ops_per_pt));
    return x;
}

// Counts usable positive observations with non-zero prior prediction and computes the
// relative-error noise floor `y_floor = max(100 ns, 0.02 * rms(y))`. Writes `valid_rows_out`
// and `y_floor_out`; returns true when at least one valid observation exists.
template<typename ObsVec>
bool compute_prior_rms_scale(const ObsVec &observations,
                             const Vec6 &prior_weights,
                             size_t *valid_rows_out,
                             double *y_floor_out) {
    double sum_sq_y = 0.0;
    size_t valid_rows = 0;
    for (const auto &obs : observations) {
        double prior_pred = 0.0;
        for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
            prior_pred += obs.x[k] * (std::max)(1e-12, prior_weights[k]);
        }
        if (prior_pred > 1e-15 && std::isfinite(prior_pred) && obs.y_ns > 0.0) {
            sum_sq_y += obs.y_ns * obs.y_ns;
            ++valid_rows;
        }
    }
    *valid_rows_out = valid_rows;
    if (valid_rows == 0) {
        *y_floor_out = 100.0;
        return false;
    }
    const double rms_y = std::sqrt(sum_sq_y / static_cast<double>(valid_rows));
    *y_floor_out = (std::max)(100.0, 0.02 * rms_y);
    return true;
}

// Solves one relative-error weighted NNLS step in dimensionless `gamma_k = beta_k / beta_{0,k}`
// regularized toward `gamma = 1` with strength `eff_lambda`. When `use_roofline_max` is true,
// only the dominant overlapped pipe feature in `{0..3}` under `cur_gamma` stays active per row.
template<typename ObsVec>
Vec6 solve_weighted_nnls_or_roofline_step(const ObsVec &observations,
                                          const Vec6 &prior_weights,
                                          const Vec6 &cur_gamma,
                                          double eff_lambda,
                                          double y_floor,
                                          bool use_roofline_max) {
    Mat6 A{};
    Vec6 b{};
    for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
        A[k][k] = eff_lambda;
        b[k] = eff_lambda;
    }

    for (const auto &obs : observations) {
        if (obs.y_ns <= 0.0) {
            continue;
        }
        Vec6 x_dimless{};
        double prior_sum = 0.0;
        for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
            x_dimless[k] = obs.x[k] * (std::max)(1e-12, prior_weights[k]);
            prior_sum += x_dimless[k];
        }
        if (prior_sum <= 1e-15 || !std::isfinite(prior_sum)) {
            continue;
        }

        if (use_roofline_max) {
            int dom_m = 0;
            double dom_val = -1.0;
            for (int m = 0; m < 4; ++m) {
                const double v = x_dimless[m] * (std::max)(1e-3, cur_gamma[m]);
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

        const double inv_y = 1.0 / (std::max)(y_floor, obs.y_ns);
        const double y_rel = obs.y_ns * inv_y;
        for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
            x_dimless[k] *= inv_y;
        }
        for (int r = 0; r < SurrogateModel::kNumFeatures; ++r) {
            b[r] += x_dimless[r] * y_rel;
            for (int c = 0; c < SurrogateModel::kNumFeatures; ++c) {
                A[r][c] += x_dimless[r] * x_dimless[c];
            }
        }
    }
    return solve_lawson_hanson_nnls(A, b);
}

// Computes the normalized dimensionless feature subgradient difference `(slow - fast) / gap`
// for a same-Func observation pair, projecting onto each observation's active bottleneck when
// `use_max_model` is true. Writes `delta_out` and returns true if non-degenerate.
template<typename Obs>
bool build_pairwise_rank_delta(const Obs &fast,
                               const Obs &slow,
                               const Vec6 &prior_weights,
                               const Vec6 &gamma,
                               double gap,
                               bool use_max_model,
                               Vec6 *delta_out) {
    int dom_slow = 0;
    int dom_fast = 0;
    if (use_max_model) {
        double vs = -1.0;
        double vf = -1.0;
        for (int m = 0; m < 4; ++m) {
            const double cs = slow.x[m] * prior_weights[m] * (std::max)(1e-3, gamma[m]);
            const double cf = fast.x[m] * prior_weights[m] * (std::max)(1e-3, gamma[m]);
            if (cs > vs) {
                vs = cs;
                dom_slow = m;
            }
            if (cf > vf) {
                vf = cf;
                dom_fast = m;
            }
        }
    }

    double norm_sq = 0.0;
    for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
        double raw_diff = slow.x[k] - fast.x[k];
        if (use_max_model && k < 4) {
            const double term_s = (k == dom_slow) ? slow.x[k] : 0.0;
            const double term_f = (k == dom_fast) ? fast.x[k] : 0.0;
            raw_diff = term_s - term_f;
        }
        const double dx = raw_diff * (std::max)(1e-12, prior_weights[k]) / gap;
        (*delta_out)[k] = dx;
        norm_sq += dx * dx;
    }
    return norm_sq > 1e-18 && std::isfinite(norm_sq);
}

// Refines dimensionless weights `gamma` in place via projected gradient descent on a
// squared-hinge pairwise ranking loss over up to 256 distinguishable same-Func pairs,
// anchored to the initial NNLS solution with weight `max(0.25, eff_lambda)`.
template<typename ObsVec>
void refine_weights_with_pairwise_rank(const ObsVec &observations,
                                       const Vec6 &prior_weights,
                                       double eff_lambda,
                                       double y_floor,
                                       bool use_max_model,
                                       Vec6 &gamma) {
    std::vector<Vec6> pair_deltas;
    const size_t n_obs = observations.size();
    for (size_t i = 0; i < n_obs && pair_deltas.size() < 256; ++i) {
        if (observations[i].func_name.empty() || observations[i].y_ns <= 0.0) {
            continue;
        }
        for (size_t j = i + 1; j < n_obs && pair_deltas.size() < 256; ++j) {
            if (observations[j].func_name != observations[i].func_name ||
                observations[j].y_ns <= 0.0) {
                continue;
            }
            const double yi = observations[i].y_ns;
            const double yj = observations[j].y_ns;
            const double gap = std::abs(yj - yi);
            if (gap <= 0.05 * (std::max)({y_floor, yi, yj})) {
                continue;  // Ignore pairs within measurement noise.
            }
            const auto &fast = (yi < yj) ? observations[i] : observations[j];
            const auto &slow = (yi < yj) ? observations[j] : observations[i];

            Vec6 delta{};
            if (build_pairwise_rank_delta(fast, slow, prior_weights, gamma, gap,
                                          use_max_model, &delta)) {
                pair_deltas.push_back(delta);
            }
        }
    }
    if (pair_deltas.empty()) {
        return;
    }

    const Vec6 anchor_gamma = gamma;
    const double inv_pairs = 1.0 / static_cast<double>(pair_deltas.size());
    const double reg_anchor = (std::max)(0.25, eff_lambda);
    for (int step = 0; step < 30; ++step) {
        Vec6 grad{};
        double diag_lip = reg_anchor * 2.0;
        for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
            grad[k] = 2.0 * reg_anchor * (gamma[k] - anchor_gamma[k]);
        }
        for (const Vec6 &delta : pair_deltas) {
            double margin = 0.0;
            double row_norm = 0.0;
            for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
                margin += delta[k] * gamma[k];
                row_norm += delta[k] * delta[k];
            }
            if (margin < 1.0) {
                const double resid = margin - 1.0;
                for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
                    grad[k] += 2.0 * inv_pairs * resid * delta[k];
                }
                diag_lip += 2.0 * inv_pairs * row_norm;
            }
        }
        const double lr = 0.5 / (std::max)(1.0, diag_lip);
        for (int k = 0; k < SurrogateModel::kNumFeatures; ++k) {
            const double next_g = (std::max)(0.0, gamma[k] - lr * grad[k]);
            if (std::isfinite(next_g)) {
                gamma[k] = next_g;
            }
        }
    }
}

// Evaluates the isotropic 4D Matern-5/2 covariance kernel with variance `sigma_f2`
// and length scale `kGPLengthScale`. Pure function.
double eval_matern52_kernel(const SurrogateModel::NumericCoords4D &a,
                            const SurrogateModel::NumericCoords4D &b,
                            double sigma_f2) {
    const double sqrt5 = std::sqrt(5.0);
    double d2 = 0.0;
    for (int d = 0; d < 4; ++d) {
        const double diff = (a[d] - b[d]) / kGPLengthScale;
        d2 += diff * diff;
    }
    const double r = std::sqrt(d2);
    const double s = sqrt5 * r;
    return sigma_f2 * (1.0 + s + (5.0 / 3.0) * d2) * std::exp(-s);
}

// Collects up to `kMaxGPPoints` most recent distinct 4D observations for `func_name`,
// recording residuals relative to `model.predict_ns(obs.x)` and writing the minimum observed
// latency to `*best_obs_ns_out`.
template<typename ObsVec>
std::vector<GPPoint> collect_recent_gp_observations(const ObsVec &observations,
                                                    const std::string &func_name,
                                                    const SurrogateModel &model,
                                                    double *best_obs_ns_out) {
    std::vector<GPPoint> pts;
    pts.reserve(kMaxGPPoints);
    double best_obs_ns = std::numeric_limits<double>::infinity();

    for (auto it = observations.rbegin();
         it != observations.rend() && pts.size() < kMaxGPPoints; ++it) {
        if (it->func_name != func_name || !it->has_coords || it->y_ns <= 0.0) {
            continue;
        }
        bool duplicate = false;
        for (const auto &existing : pts) {
            double d2 = 0.0;
            for (int d = 0; d < 4; ++d) {
                const double diff = existing.z[d] - it->coords4d[d];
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
        const double prior_mu = model.predict_ns(it->x);
        pts.push_back(GPPoint{it->coords4d, it->y_ns, it->y_ns - prior_mu});
        best_obs_ns = (std::min)(best_obs_ns, it->y_ns);
    }

    *best_obs_ns_out = best_obs_ns;
    return pts;
}

// Factorizes `K + noise_var * I = L * L^T` for the Matern-5/2 kernel over `pts` and solves
// `(K + noise_var * I) * alpha = residual` for GP posterior mean interpolation. Writes `gp_out`
// and returns false if the covariance matrix is numerically non-SPD.
bool fit_matern52_cholesky_alpha(const std::vector<GPPoint> &pts,
                                 double best_obs_ns,
                                 GPCholeskyModel *gp_out) {
    const size_t n = pts.size();
    double var_sum = 0.0;
    for (const auto &pt : pts) {
        var_sum += pt.residual_ns * pt.residual_ns;
    }
    const double sigma_f = (std::max)(0.10 * best_obs_ns, std::sqrt(var_sum / static_cast<double>(n)));
    const double sigma_f2 = sigma_f * sigma_f;
    const double noise_var = (std::max)(1e-6, 0.02 * sigma_f2);
    gp_out->sigma_f2 = sigma_f2;

    auto &L = gp_out->L;
    for (size_t i = 0; i < n; ++i) {
        for (size_t j = 0; j <= i; ++j) {
            double sum = eval_matern52_kernel(pts[i].z, pts[j].z, sigma_f2);
            if (i == j) {
                sum += noise_var;
            }
            for (size_t k = 0; k < j; ++k) {
                sum -= L[i][k] * L[j][k];
            }
            if (i == j) {
                if (sum <= 1e-12 || !std::isfinite(sum)) {
                    return false;
                }
                L[i][j] = std::sqrt(sum);
            } else {
                L[i][j] = sum / L[j][j];
            }
        }
    }

    std::array<double, kMaxGPPoints> u{};
    for (size_t i = 0; i < n; ++i) {
        double sum = pts[i].residual_ns;
        for (size_t k = 0; k < i; ++k) {
            sum -= L[i][k] * u[k];
        }
        u[i] = sum / L[i][i];
    }
    for (int i = static_cast<int>(n) - 1; i >= 0; --i) {
        const size_t ui = static_cast<size_t>(i);
        double sum = u[ui];
        for (size_t k = ui + 1; k < n; ++k) {
            sum -= L[k][ui] * gp_out->alpha[k];
        }
        gp_out->alpha[ui] = sum / L[ui][ui];
    }
    return true;
}

// Evaluates the GP posterior mean and variance at `z_cand` and returns the optimistic
// minimization score `best_obs_ns - EI` (or `max(0, mu_post)` when `EI <= 1e-3`).
double evaluate_gp_expected_improvement(const std::vector<GPPoint> &pts,
                                        const GPCholeskyModel &gp,
                                        const SurrogateModel::NumericCoords4D &z_cand,
                                        double base_mean_ns,
                                        double best_obs_ns) {
    const size_t n = pts.size();
    std::array<double, kMaxGPPoints> k_star{};
    double mu_post = base_mean_ns;
    for (size_t i = 0; i < n; ++i) {
        k_star[i] = eval_matern52_kernel(z_cand, pts[i].z, gp.sigma_f2);
        mu_post += k_star[i] * gp.alpha[i];
    }

    std::array<double, kMaxGPPoints> v{};
    double v_norm2 = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double sum = k_star[i];
        for (size_t k = 0; k < i; ++k) {
            sum -= gp.L[i][k] * v[k];
        }
        v[i] = sum / gp.L[i][i];
        v_norm2 += v[i] * v[i];
    }
    const double var_post = (std::max)(0.0, gp.sigma_f2 - v_norm2);
    const double sigma_post = std::sqrt(var_post);
    if (!std::isfinite(mu_post) || !std::isfinite(sigma_post)) {
        return base_mean_ns;
    }

    double ei_ns = 0.0;
    if (sigma_post > 1e-6) {
        const double z_score = (best_obs_ns - mu_post) / sigma_post;
        const double pdf = 0.3989422804014327 * std::exp(-0.5 * z_score * z_score);
        const double cdf = 0.5 * (1.0 + std::erf(z_score * 0.7071067811865475));
        ei_ns = (best_obs_ns - mu_post) * cdf + sigma_post * pdf;
    } else {
        ei_ns = (std::max)(0.0, best_obs_ns - mu_post);
    }

    return (ei_ns > 1e-3) ? (best_obs_ns - ei_ns) : (std::max)(0.0, mu_post);
}

// Mode components: RooflineMax and Hybrid predict with the max-of-pipes model, PairwiseRank and
// Hybrid refine weights with pairwise ranking, and only Hybrid uses the per-Func GP.
bool uses_max_model(SurrogateMode mode) {
    return mode == SurrogateMode::RooflineMax || mode == SurrogateMode::Hybrid;
}

bool uses_pairwise_rank(SurrogateMode mode) {
    return mode == SurrogateMode::PairwiseRank || mode == SurrogateMode::Hybrid;
}

bool uses_gp(SurrogateMode mode) {
    return mode == SurrogateMode::Hybrid;
}

}  // namespace

SurrogateModel::SurrogateModel(const HardwareModel &hw_model)
    : prior_weights_(derive_roofline_prior_weights(hw_model)),
      weights_(prior_weights_) {
}

SurrogateModel::SurrogateModel(const HardwareProfile &hw)
    : SurrogateModel(HardwareModel::from_profile(Target(), hw)) {
}

SurrogateModel::FeatureVec SurrogateModel::compute_roofline_prior(const HardwareProfile &hw) {
    return derive_roofline_prior_weights(HardwareModel::from_profile(Target(), hw));
}

SurrogateModel::FeatureVec SurrogateModel::extract_features(const FuncScheduleSpec &spec,
                                                            const FuncNode &node,
                                                            const FuncProfileMetrics *metrics,
                                                            const HardwareProfile &hw,
                                                            const EvaluatedFuncState *eval_state) {
    const int64_t root_pts_i64 = (std::max)(int64_t{1}, node.estimated_root_points);
    const double root_pts = static_cast<double>(root_pts_i64);
    const StageOpRates rates = accumulate_stage_op_rates(spec, node, root_pts_i64);
    if (metrics != nullptr && has_measured_profile_counters(*metrics)) {
        return extract_measured_features(spec, node, *metrics, hw, rates, root_pts);
    }
    return estimate_analytical_features(spec, node, hw, rates, root_pts, eval_state);
}

SurrogateModel::FeatureVec SurrogateModel::extract_features_from_cost_terms(
    const StageCostTerms &terms,
    const FuncProfileMetrics *metrics) {
    FeatureVec x = terms.to_surrogate_features();
    for (double &v : x) {
        v = std::isfinite(v) ? (std::max)(0.0, v) : 0.0;
    }
    if (metrics == nullptr || !has_measured_profile_counters(*metrics)) {
        return x;
    }

    const uint64_t meas_rw = metrics->bytes_loaded + metrics->bytes_stored;
    if (meas_rw > 0) {
        const double meas_bytes = static_cast<double>(meas_rw);
        const double est_bytes = x[1] + x[2] + x[3];
        if (est_bytes > 0.0) {
            const double scale = meas_bytes / est_bytes;
            x[1] *= scale;
            x[2] *= scale;
            x[3] *= scale;
        } else {
            x[2] = meas_bytes;
        }
    }
    if (metrics->device_copy_bytes > 0) {
        x[3] += static_cast<double>(metrics->device_copy_bytes);
    }
    if (metrics->parallel_tasks > 0 || metrics->num_allocs > 0) {
        x[4] = static_cast<double>(metrics->parallel_tasks + 4 * metrics->num_allocs);
    }
    if ((metrics->scalar_loads + metrics->scalar_stores + metrics->vector_loads +
         metrics->vector_stores + metrics->gathers + metrics->scatters) > 0) {
        x[5] = static_cast<double>(metrics->scalar_loads + metrics->scalar_stores +
                                   4 * (metrics->gathers + metrics->scatters));
    }
    return x;
}

void SurrogateModel::record_subgraph_wall_observation(const ScheduleTree &cand,
                                                      const FuncGraphInfo &dag,
                                                      const TraceReport &trace,
                                                      const Subgraph &sg,
                                                      const HardwareModel &hw_model,
                                                      const PrunerConfig &ptune,
                                                      double measured_wall_ns) {
    if (!(measured_wall_ns > 0.0) || !std::isfinite(measured_wall_ns) || sg.func_indices.empty()) {
        return;
    }
    const SubgraphFootprintPlan plan =
        compute_subgraph_footprints(cand, dag, trace, sg, hw_model.raw_profile);
    const SubgraphCostBreakdown bd =
        evaluate_subgraph_cost_breakdown_readonly(cand, dag, trace, sg, plan, hw_model, ptune);
    const FuncId sink_id = static_cast<FuncId>(
        !sg.root_cut_func_indices.empty() ? sg.root_cut_func_indices.back() : sg.func_indices.back());
    const FuncNode *sink_node = dag.node_at(sink_id);
    const FuncScheduleSpec *sink_spec = (sink_node != nullptr) ? cand.spec_for(*sink_node) : nullptr;
    if (sink_node != nullptr && sink_spec != nullptr) {
        const NumericCoords4D coords = extract_numeric_coords(*sink_spec);
        add_observation(bd.total.to_surrogate_features(), measured_wall_ns, sink_node->name, &coords);
    } else {
        add_observation(bd.total.to_surrogate_features(), measured_wall_ns);
    }
}

SurrogateModel::NumericCoords4D SurrogateModel::extract_numeric_coords(const FuncScheduleSpec &spec) {
    const double lx = std::log2(static_cast<double>((std::max)(1, spec.tile_x)));
    const double ly = std::log2(static_cast<double>((std::max)(1, spec.tile_y)));
    const double lu = std::log2(static_cast<double>((std::max)(1, spec.unroll_factor)));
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
        obs.x[k] = (std::max)(0.0, x[k]);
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

    size_t valid_rows = 0;
    double y_floor = 100.0;
    if (!compute_prior_rms_scale(observations_, prior_weights_, &valid_rows, &y_floor)) {
        weights_ = prior_weights_;
        return;
    }

    const double base_lambda = std::isfinite(ridge_lambda) ? (std::max)(0.0, ridge_lambda) : 1.0;
    const double eff_lambda = base_lambda / (std::max)(1.0, static_cast<double>(valid_rows) / 8.0);
    const bool use_max_model = uses_max_model(mode);

    Vec6 gamma{};
    gamma.fill(1.0);
    if (use_max_model) {
        for (int iter = 0; iter < 6; ++iter) {
            const Vec6 next_gamma = solve_weighted_nnls_or_roofline_step(
                observations_, prior_weights_, gamma, eff_lambda, y_floor, /*use_roofline_max=*/true);
            double max_diff = 0.0;
            for (int k = 0; k < kNumFeatures; ++k) {
                max_diff = (std::max)(max_diff, std::abs(next_gamma[k] - gamma[k]));
            }
            gamma = next_gamma;
            if (max_diff < 1e-6) {
                break;
            }
        }
    } else {
        gamma = solve_weighted_nnls_or_roofline_step(
            observations_, prior_weights_, gamma, eff_lambda, y_floor, /*use_roofline_max=*/false);
    }

    if (uses_pairwise_rank(mode)) {
        refine_weights_with_pairwise_rank(
            observations_, prior_weights_, eff_lambda, y_floor, use_max_model, gamma);
    }

    FeatureVec fitted{};
    for (int k = 0; k < kNumFeatures; ++k) {
        const double w = gamma[k] * prior_weights_[k];
        if (!std::isfinite(w)) {
            weights_ = prior_weights_;
            return;
        }
        fitted[k] = (std::max)(0.0, w);
    }
    weights_ = fitted;
}

double SurrogateModel::predict_ns(const FeatureVec &x) const {
    if (uses_max_model(active_mode_)) {
        double max_pipe = 0.0;
        for (int m = 0; m < 4; ++m) {
            if (std::isfinite(x[m]) && std::isfinite(weights_[m])) {
                max_pipe = (std::max)(max_pipe, (std::max)(0.0, x[m]) * (std::max)(0.0, weights_[m]));
            }
        }
        double overhead = 0.0;
        for (int k = 4; k < kNumFeatures; ++k) {
            if (std::isfinite(x[k]) && std::isfinite(weights_[k])) {
                overhead += (std::max)(0.0, x[k]) * (std::max)(0.0, weights_[k]);
            }
        }
        const double pred = max_pipe + overhead;
        return std::isfinite(pred) ? (std::max)(0.0, pred) : 0.0;
    }

    double pred = 0.0;
    for (int k = 0; k < kNumFeatures; ++k) {
        if (std::isfinite(x[k]) && std::isfinite(weights_[k])) {
            pred += (std::max)(0.0, x[k]) * (std::max)(0.0, weights_[k]);
        }
    }
    return std::isfinite(pred) ? (std::max)(0.0, pred) : 0.0;
}

double SurrogateModel::predict_func_candidate_score_ns(const std::string &func_name,
                                                       const FuncScheduleSpec &spec,
                                                       const FeatureVec &x,
                                                       bool *used_gp) const {
    const double base_mean_ns = predict_ns(x);
    if (!uses_gp(active_mode_) || func_name.empty()) {
        return base_mean_ns;
    }

    double best_obs_ns = std::numeric_limits<double>::infinity();
    const std::vector<GPPoint> pts =
        collect_recent_gp_observations(observations_, func_name, *this, &best_obs_ns);
    if (pts.size() < 4 || !std::isfinite(best_obs_ns)) {
        return base_mean_ns;
    }

    GPCholeskyModel gp;
    if (!fit_matern52_cholesky_alpha(pts, best_obs_ns, &gp)) {
        return base_mean_ns;
    }

    if (used_gp != nullptr) {
        *used_gp = true;
    }
    const NumericCoords4D z_cand = extract_numeric_coords(spec);
    return evaluate_gp_expected_improvement(pts, gp, z_cand, base_mean_ns, best_obs_ns);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
