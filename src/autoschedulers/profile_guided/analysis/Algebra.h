#ifndef HALIDE_PROFILE_GUIDED_ANALYSIS_ALGEBRA_H
#define HALIDE_PROFILE_GUIDED_ANALYSIS_ALGEBRA_H

// Target- and hardware-independent expression & access-relation algebra (Layer 1),
// plus small `Expr` queries and rewrites shared with `Analyzer`.
// Intentionally excludes HardwareProfile, Target, and TuningConfig.

#include "HalidePlugin.h"

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Number of IR nodes in `e`, counting stops shortly after exceeding `limit`.
int expr_node_count_bounded(const Expr &e, int limit);

// Substitutes every `Let` whose (already unfolded) value has at most `max_let_nodes` IR nodes.
Expr unfold_small_lets(const Expr &e, int max_let_nodes = 32);

// True if `e` reads memory (`Load`, Halide/Image `Call`, or a let variable bound to such an
// expression in `let_load_scope`).
bool expr_has_data_load(const Expr &e, Scope<int> &let_load_scope);

// True if `e` references any variable named in `vars`.
bool expr_uses_any_var(const Expr &e, const std::set<std::string> &vars);

// True if `name` is a transcendental math extern (`sin_f32`, `fast_exp`, `halide_log`, ...).
bool is_transcendental_name(const std::string &name);

// Canonicalizes a copy of `e` for static algebraic inspection:
//   1. Unfolds local `Let` bindings whose value has <= `max_let_nodes` IR nodes,
//   2. Simplifies affine/boolean/modular structure via `Halide::Internal::simplify`,
//   3. Lifts widening/halving/saturating idioms via `Halide::Internal::find_intrinsics`.
Expr canonicalize_for_algebra(const Expr &e, int max_let_nodes = 32);

enum class CoordKind : uint8_t {
    Invariant = 0,        // Independent of consumer pure/RVar loops: d(a_p)/d(u) == 0
    Affine = 1,           // floor((scale_num * u + [min_offset..max_offset]) / scale_den)
    Monotone = 2,         // Non-affine but monotonic in u (`is_monotonic` Increasing/Decreasing)
    BoundedGather = 3,    // Data-dependent Load/Call with provably bounded static interval
    UnboundedGather = 4,  // Data-dependent Load/Call requiring full producer extent on dim p
};

struct DimRelation {
    CoordKind kind = CoordKind::Invariant;
    int var_ordinal = -1;  // [0..n-1] = pure var, [n..n+k-1] = rvar, -1 = invariant/multi-var
    bool depends_on_rvar = false;
    uint32_t var_dep_mask = 0;  // Bitmask of consumer (pure + rvar) ordinals referenced (up to 32)
    int scale_num = 1;          // Rational Jacobian numerator p (p > 1 => strided / downsample)
    int scale_den = 1;          // Rational Jacobian denominator q (q > 1 => upsample / repeat)
    int64_t min_offset = 0;     // Lower constant offset at a single consumer point
    int64_t max_offset = 0;     // Upper constant offset (stencil_span = max_offset - min_offset + 1)
    int phase_period = 1;       // LCM modulus m from Mod(u, m) / Div(u, m)
    int distinct_exprs = 1;     // Distinct symbolic index Exprs across call sites (gather selectivity)

    int64_t stencil_span() const {
        return max_offset >= min_offset ? (max_offset - min_offset + 1) : 1;
    }

    bool is_identity_on(int expected_pure_ordinal) const {
        return kind == CoordKind::Affine && !depends_on_rvar &&
               var_ordinal == expected_pure_ordinal &&
               var_dep_mask == (expected_pure_ordinal >= 0 && expected_pure_ordinal < 32 ?
                                    (uint32_t{1} << expected_pure_ordinal) :
                                    uint32_t{0}) &&
               scale_num == 1 && scale_den == 1 && min_offset == 0 && max_offset == 0;
    }

    bool is_data_dependent() const {
        return kind == CoordKind::BoundedGather || kind == CoordKind::UnboundedGather;
    }
};

struct AccessRelation {
    int producer_dims = 0;
    int consumer_pure_dims = 0;
    int consumer_rvars = 0;
    int call_site_count = 1;
    std::vector<DimRelation> dims;

    static AccessRelation identity(int num_dims);

    // Exact algebraic relation of `u -> w` when intermediate `v` (`u -> v -> w`) is inlined.
    static AccessRelation compose(const AccessRelation &u_to_v, const AccessRelation &v_to_w);

    // Joins two call-site relations to the same producer within one consumer stage.
    static AccessRelation unify(const AccessRelation &a, const AccessRelation &b);

    bool is_pointwise_identity() const;
    bool is_pure_spatial_affine(int spatial_dims = 2) const;
    bool supports_sliding_along(int consumer_pure_dim) const;
    bool has_crossed_stride1() const;
    double reuse_ratio(const std::vector<int64_t> &consumer_box,
                       const std::vector<int64_t> &producer_box) const;
    int64_t evaluated_points_per_consumer_point(const std::vector<int64_t> &prod_extents) const;
};

AccessRelation analyze_call_access(
    const std::vector<std::string> &consumer_pure_vars,
    const std::vector<std::string> &consumer_rvars,
    const std::vector<Expr> &call_args,
    const std::vector<int64_t> &producer_extents = {},
    int max_let_nodes = 32);

AccessRelation analyze_multi_site_access(
    const std::vector<std::string> &consumer_pure_vars,
    const std::vector<std::string> &consumer_rvars,
    const std::vector<std::vector<Expr>> &sites_args,
    const std::vector<int64_t> &producer_extents = {},
    int max_let_nodes = 32);

struct OpSpectrum {
    int64_t fp32_ops = 0;
    int64_t fp16_ops = 0;
    int64_t int32_ops = 0;
    int64_t narrow_int_ops = 0;
    int64_t widening_macc_ops = 0;
    int64_t transcendental_ops = 0;
    int64_t select_ops = 0;
    int64_t loads = 0;
    int64_t stores = 0;
    int min_elem_bytes = 4;

    int64_t total_alu_ops() const {
        return fp32_ops + fp16_ops + int32_ops + narrow_int_ops +
               2 * widening_macc_ops + 8 * transcendental_ops + select_ops;
    }
};

enum class AssocOpKind : uint8_t {
    None = 0,
    Sum = 1,
    Prod = 2,
    Min = 3,
    Max = 4,
    Other = 5,
};

struct ContractionTrait {
    AssocOpKind op = AssocOpKind::None;
    bool associative = false;
    bool commutative = false;
    bool is_bilinear_mma = false;  // True iff `op == Sum` over a product of >= 2 RVar operands
    Type lhs_type = Float(32);
    Type rhs_type = Float(32);
    Type acc_type = Float(32);
};

struct ScatterTrait {
    std::vector<int> pure_tileable_dims;
    bool associative = false;
    bool commutative = false;
    uint32_t injective_rvar_mask = 0;
};

// Present when an update stage reads its own Func at a different RVar-dependent coordinate
// (a sequential recurrence along its RVars).
struct ScanTrait {};

struct BranchFoldTrait {
    bool is_identity_image_wrapper = false;
    bool has_select_or_mux = false;
    bool is_pure_select_mux_only = false;
};

struct StageAlgebra {
    OpSpectrum ops;
    std::optional<ContractionTrait> contraction;
    std::optional<ScatterTrait> scatter;
    std::optional<ScanTrait> scan;
    BranchFoldTrait branch_folding;
};

StageAlgebra analyze_stage_definition(
    const std::string &func_name,
    const std::vector<std::string> &func_pure_args,
    const Definition &def,
    bool is_pure_stage,
    int max_let_nodes = 32);

// Convenience helpers for unit tests on raw `Expr`s without a `Pipeline`:
StageAlgebra analyze_pure_expr(const std::vector<Var> &pure_vars, const Expr &value);
StageAlgebra analyze_reduction_expr(const std::vector<Var> &pure_vars,
                                    const Expr &rhs_update_term,
                                    AssocOpKind update_op = AssocOpKind::Sum);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_ANALYSIS_ALGEBRA_H
