#include "Halide.h"

#include <cstdio>
#include <numeric>
#include <set>
#include <vector>

using namespace Halide;
using namespace Halide::Internal;

namespace {

int failures = 0;

// Expand a MultiRamp (with const base and const strides) to a flat vector
// using the same innermost-fastest enumeration the IR uses.
std::vector<int> expand(const MultiRamp &m) {
    auto cb = as_const_int(simplify(m.base));
    internal_assert(cb) << "expand() only supports const bases, got " << m.base << "\n";
    int64_t b = *cb;
    std::vector<int64_t> strides;
    for (const Expr &s : m.strides) {
        auto cs = as_const_int(simplify(s));
        internal_assert(cs) << "expand() only supports const strides, got " << s << "\n";
        strides.push_back(*cs);
    }
    int total = 1;
    for (int n : m.lanes) {
        total *= n;
    }
    std::vector<int> result;
    result.reserve(total);
    for (int flat = 0; flat < total; flat++) {
        int rem = flat;
        int64_t v = b;
        for (size_t i = 0; i < m.lanes.size(); i++) {
            int idx = rem % m.lanes[i];
            rem /= m.lanes[i];
            v += strides[i] * idx;
        }
        result.push_back((int)v);
    }
    return result;
}

void print_vec(const std::vector<int> &v) {
    printf("[");
    for (size_t i = 0; i < v.size(); i++) {
        printf("%s%d", i ? ", " : "", v[i]);
    }
    printf("]");
}

void check_seq(const std::vector<int> &got, const std::vector<int> &want,
               const char *msg, int line) {
    if (got != want) {
        printf("FAIL at %d: %s\n  got ", line, msg);
        print_vec(got);
        printf("\n  want ");
        print_vec(want);
        printf("\n");
        failures++;
    }
}

#define CHECK(cond, msg)                               \
    do {                                               \
        if (!(cond)) {                                 \
            printf("FAIL at %d: %s\n", __LINE__, msg); \
            failures++;                                \
        }                                              \
    } while (0)

#define CHECK_SEQ_LIT(got, msg, ...) check_seq((got), std::vector<int>{__VA_ARGS__}, (msg), __LINE__)
#define CHECK_SEQ(got, want, msg) check_seq((got), (want), (msg), __LINE__)

// ---- MultiRamp::add ------------------------------------------------------

void check_add_refinable_shapes() {
    // From the math problem: A = ramp(0,1,6) = [0,1,2,3,4,5],
    //                        B = ramp(ramp(0,2,2),100,3) = [0,2,100,102,200,202],
    //                   A + B = [0,3,102,105,204,207].
    // Shapes (6,) and (2,3) (innermost first) must refine to (2,3).
    MultiRamp A{0, {1}, {6}};
    MultiRamp B{0, {2, 100}, {2, 3}};
    CHECK(A.add(B), "add with refinable shapes");
    CHECK_SEQ_LIT(expand(A), "refinable-shape add values", 0, 3, 102, 105, 204, 207);
}

void check_add_same_shape() {
    MultiRamp A{10, {3, 100}, {4, 2}};
    MultiRamp B{5, {-1, 50}, {4, 2}};
    auto a_seq = expand(A), b_seq = expand(B);
    CHECK(A.add(B), "same-shape add");
    std::vector<int> want(8);
    for (size_t i = 0; i < a_seq.size(); i++) {
        want[i] = a_seq[i] + b_seq[i];
    }
    CHECK_SEQ(expand(A), want, "same-shape add values");
}

void check_add_incompatible_shapes() {
    // Shapes with innermost sizes 3 vs 2 and outer sizes 2 vs 3 can't refine.
    MultiRamp A{0, {1, 100}, {3, 2}};
    MultiRamp B{0, {1, 100}, {2, 3}};
    CHECK(!A.add(B), "incompatible shapes rejected");
}

void check_add_cancels_to_zero() {
    // 2·A + (-2)·A should simplify to a single zero-stride dim (one flat dim
    // of the total lane count).
    MultiRamp A{7, {3, 100}, {4, 2}};
    MultiRamp B = A;
    A.mul(2);
    B.mul(-2);
    CHECK(A.add(B), "add of cancelling multiramps");
    CHECK(A.lanes.size() == 1, "cancelled add should collapse to 1 dim");
    if (A.lanes.size() == 1) {
        CHECK(A.lanes[0] == 8, "cancelled add lanes = 8");
        auto s = as_const_int(simplify(A.strides[0]));
        CHECK(s && *s == 0, "cancelled add stride = 0");
        auto b = as_const_int(simplify(A.base));
        CHECK(b && *b == 0, "cancelled add base = 0");
    }
}

void check_add_scaled_outer() {
    // Regression test for the stride-scaling bug: adding a 1D ramp of length 6
    // to a 2D ramp with shape (2,3) must scale the 1D's stride by 2 when
    // producing the outer dim of the result.
    //   A = ramp(0,1,6)          -> [0,1,2,3,4,5]
    //   B = ramp(ramp(0,0,2),100,3) = broadcast(0,2) then + ramp-of-100s
    //                             -> [0,0,100,100,200,200]
    //   A+B = [0,1,102,103,204,205]
    MultiRamp A{0, {1}, {6}};
    MultiRamp B{0, {0, 100}, {2, 3}};
    CHECK(A.add(B), "scaled-outer add");
    CHECK_SEQ_LIT(expand(A), "scaled-outer values", 0, 1, 102, 103, 204, 205);
}

// ---- MultiRamp::div -----------------------------------------------------

void check_div_pure_carry_const() {
    MultiRamp A{8, {4, 12}, {2, 3}};
    auto a_seq = expand(A);
    CHECK(A.div(4), "pure-carry div (const k)");
    std::vector<int> want(a_seq.size());
    for (size_t i = 0; i < a_seq.size(); i++) {
        want[i] = a_seq[i] / 4;
    }
    CHECK_SEQ(expand(A), want, "pure-carry div values");
}

void check_div_symbolic_strides() {
    // Symbolic base and strides, all provably multiples of the denominator —
    // every dim is pure carry.
    Var v("v");
    MultiRamp A{2 * v, {2 * v, 8 * v}, {4, 5}};
    CHECK(A.div(2), "pure-carry div with symbolic strides");
    if (A.strides.size() == 2) {
        // Strides become (2*v/2, 8*v/2) = (v, 4*v).
        Expr want0 = simplify(A.strides[0] - v);
        Expr want1 = simplify(A.strides[1] - 4 * v);
        CHECK(is_const_zero(want0), "sym-stride div inner");
        CHECK(is_const_zero(want1), "sym-stride div outer");
    }
}

void check_div_merges_adjacent_pure_carry() {
    // Two pure-carry input dims whose output strides line up should collapse
    // into a single output dim.
    // Input values: 0, 4, 8, 12, 16, 20 (strides [4, 12], lanes [3, 2]).
    // Divided by 4: 0, 1, 2, 3, 4, 5 — a flat 1D ramp of length 6.
    MultiRamp A{0, {4, 12}, {3, 2}};
    CHECK(A.div(4), "div of two pure-carry dims");
    CHECK(A.lanes.size() == 1, "adjacent dims should merge into one");
    if (A.lanes.size() == 1) {
        CHECK(A.lanes[0] == 6, "merged lane count");
    }
    CHECK_SEQ_LIT(expand(A), "merged values", 0, 1, 2, 3, 4, 5);
}

void check_div_with_split() {
    // ramp(0,2,6) / 4 = [0,0,1,1,2,2], needs a split of dim 6 -> (2,3).
    MultiRamp A{0, {2}, {6}};
    CHECK(A.div(4), "div with split");
    CHECK_SEQ_LIT(expand(A), "split div values", 0, 0, 1, 1, 2, 2);
}

void check_div_split_with_symbolic_stride() {
    // Non-constant stride whose residue mod k is still pinned down: stride
    // is 4*v + 2, which is always ≡ 2 (mod 4). The split needs p=2, which
    // divides 6. The budget check uses r = 2 only.
    Var v("v");
    MultiRamp A{0, {4 * v + 2}, {6}};
    CHECK(A.div(4), "div split with symbolic stride");
    // Expected shape after split: lanes (2, 3); inner stride = (4v+2)/4
    // (symbolic), outer stride = (4v+2)*2/4 = 2v+1.
    CHECK(A.lanes.size() == 2, "split produced two output dims");
    if (A.lanes.size() == 2) {
        CHECK(A.lanes[0] == 2 && A.lanes[1] == 3, "split lanes (2, 3)");
        // Outer stride should simplify to 2v + 1.
        Expr outer = simplify(A.strides[1]);
        Expr want = simplify(2 * v + 1);
        CHECK(equal(outer, want), "outer stride is 2v+1");
    }
}

void check_div_rejects_non_multiramp() {
    // ramp(0,1,5)/2 = [0,0,1,1,2], not a multiramp (5 has no usable factor).
    MultiRamp A{0, {1}, {5}};
    CHECK(!A.div(2), "should reject ramp(0,1,5)/2");
}

void check_div_rejects_unaligned_base() {
    // ramp(2,2,6)/4 = [0,1,1,2,2,3] would be a multiramp, but a base at
    // position 2 of its bucket leaves a budget of 1, and even the split
    // (p = 2) needs 2.
    MultiRamp A{2, {2}, {6}};
    CHECK(!A.div(4), "should reject div when base isn't aligned");
}

int64_t floor_div(int64_t a, int64_t b) {
    return (a - (((a % b) + b) % b)) / b;
}

// Check that div and mod by k of a const MultiRamp are accepted (or not) as
// expected, and when accepted, that they match per-lane Euclidean division.
void check_div_mod_by(const MultiRamp &m, int k, bool expect_ok, int line) {
    auto values = expand(m);
    for (bool is_div : {true, false}) {
        MultiRamp r = m;
        bool ok = is_div ? r.div(k) : r.mod(k);
        if (ok != expect_ok) {
            printf("FAIL at %d: %s by %d %s\n", line, is_div ? "div" : "mod", k,
                   ok ? "unexpectedly accepted" : "unexpectedly rejected");
            failures++;
            continue;
        }
        if (ok) {
            std::vector<int> want;
            for (int v : values) {
                int64_t q = floor_div(v, k);
                want.push_back((int)(is_div ? q : v - q * k));
            }
            check_seq(expand(r), want, is_div ? "div values" : "mod values", line);
        }
    }
}

#define CHECK_DIV_MOD(m, k, ok) check_div_mod_by((m), (k), (ok), __LINE__)

void check_div_mod_unaligned_base() {
    // Base at position r0 of its bucket leaves a budget of k-1-r0.
    // ramp(1,1,2)/4: positions 1, 2. Budget 2, spends 1.
    CHECK_DIV_MOD((MultiRamp{1, {1}, {2}}), 4, true);
    // ramp(2,1,2)/4: positions 2, 3. Budget 1, spends exactly 1.
    CHECK_DIV_MOD((MultiRamp{2, {1}, {2}}), 4, true);
    // ramp(3,1,2)/4: positions 3, 4. Budget 0, crosses into the next bucket.
    CHECK_DIV_MOD((MultiRamp{3, {1}, {2}}), 4, false);
    // ramp(6,1,4)/4 = [1,1,2,2]: a split (p = 4) doesn't fit the budget of 1.
    CHECK_DIV_MOD((MultiRamp{6, {1}, {4}}), 4, false);
    // A split that exactly exhausts the budget: ramp(1,2,6)/4 = [0,0,1,1,2,2]
    // has r0 = 1, so budget 2, and the inner half (p = 2) spends 2.
    CHECK_DIV_MOD((MultiRamp{1, {2}, {6}}), 4, true);
    // Two flex dims jointly exhausting the budget: base 2, strides [1, 2],
    // lanes [2, 2], k = 6. Values 2, 3, 4, 5; budget 3 = 1 + 2.
    CHECK_DIV_MOD((MultiRamp{2, {1, 2}, {2, 2}}), 6, true);
    // ... and one more than the budget: values 3, 4, 5, 6.
    CHECK_DIV_MOD((MultiRamp{3, {1, 2}, {2, 2}}), 6, false);
    // A pure-carry outer dim spends nothing: base 5, strides [1, 8], lanes
    // [3, 4], k = 8. Values 5..7, 13..15, ... Budget 2, inner spends 2.
    CHECK_DIV_MOD((MultiRamp{5, {1, 8}, {3, 4}}), 8, true);
    // A negative base.
    CHECK_DIV_MOD((MultiRamp{-6, {1, 4}, {2, 3}}), 4, true);
}

void check_div_mod_negative_strides() {
    // Strides are reduced to their Euclidean residue, so s = -3 behaves as
    // one step down a bucket and 1 along it: ramp(0,-3,2) = [0,-3], /4 =
    // [0,-1], %4 = [0,1].
    CHECK_DIV_MOD((MultiRamp{0, {-3}, {2}}), 4, true);
    // The same with r0 = 2, which exactly exhausts the budget of 1.
    CHECK_DIV_MOD((MultiRamp{2, {-3}, {2}}), 4, true);
    // ... and with r0 = 3, which overflows it.
    CHECK_DIV_MOD((MultiRamp{3, {-3}, {2}}), 4, false);
    // Pure-carry negative strides.
    CHECK_DIV_MOD((MultiRamp{2, {1, -8}, {2, 3}}), 8, true);
    // A descending dense run, ramp(3,-1,4) = [3,2,1,0], is constant under /4,
    // but its residue 3 per step looks like a climb, so it's (conservatively)
    // rejected.
    CHECK_DIV_MOD((MultiRamp{3, {-1}, {4}}), 4, false);
}

void check_div_mod_symbolic_base_alignment() {
    // A symbolic base whose residue only an alignment callback knows.
    Var v("v");
    AlignmentLookup v_is_8k_plus_4 = [](const std::string &name) {
        return name == "v" ? ModulusRemainder{8, 4} : ModulusRemainder{};
    };
    MultiRamp A{v + 2, {1, 32}, {2, 3}};
    {
        MultiRamp r = A;
        CHECK(!r.div(4), "unknown base residue rejects div");
        CHECK(!r.mod(4), "unknown base residue rejects mod");
    }
    {
        // (8k + 6) / 4 over lanes [2, 3]: positions 2, 3 fit the budget of 1.
        MultiRamp r = A;
        CHECK(r.div(4, v_is_8k_plus_4), "aligned base div");
        CHECK(r.lanes.size() == 2 && r.lanes[0] == 2 && r.lanes[1] == 3, "aligned base div lanes");
        if (r.strides.size() == 2) {
            CHECK(is_const_zero(simplify(r.strides[0])), "aligned base div inner stride");
            CHECK(is_const(simplify(r.strides[1]), 8), "aligned base div outer stride");
        }
        CHECK(equal(simplify(r.base), simplify((v + 2) / 4)), "aligned base div base");
    }
    {
        MultiRamp r = A;
        CHECK(r.mod(4, v_is_8k_plus_4), "aligned base mod");
        CHECK_SEQ_LIT(expand(r), "aligned base mod values", 2, 3, 2, 3, 2, 3);
    }
    {
        // Through is_multiramp: (ramp(v + 6, 1, 2) % 4) is ramp(2, 1, 2).
        Expr e = Mod::make(Ramp::make(v + 6, 1, 2), Broadcast::make(4, 2));
        MultiRamp m;
        CHECK(!is_multiramp(e, Scope<Expr>::empty_scope(), &m), "is_multiramp needs the alignment");
        CHECK(is_multiramp(e, Scope<Expr>::empty_scope(), &m, v_is_8k_plus_4), "is_multiramp with alignment");
        CHECK_SEQ_LIT(expand(m), "is_multiramp with alignment values", 2, 3);
    }
}

void check_div_rejects_symbolic_denominator() {
    // A symbolic (non-constant) denominator should fail cleanly. The code
    // needs k as a known positive integer to reason about bucket sizes.
    Var k("k");
    MultiRamp A{0, {1}, {4}};
    CHECK(!A.div(k), "should reject div with symbolic denominator");
    CHECK(!A.mod(k), "should reject mod with symbolic denominator");
}

// ---- MultiRamp::mod -----------------------------------------------------

void check_mod_basic() {
    MultiRamp A{0, {1}, {6}};
    CHECK(A.mod(2), "mod basic");
    CHECK_SEQ_LIT(expand(A), "mod basic values", 0, 1, 0, 1, 0, 1);
}

void check_mod_with_split() {
    MultiRamp A{0, {2}, {6}};
    CHECK(A.mod(4), "mod with split");
    CHECK_SEQ_LIT(expand(A), "mod split values", 0, 2, 0, 2, 0, 2);
}

void check_mod_symbolic_strides() {
    // Symbolic base and strides, all provably multiples of the denominator:
    // mod result is entirely zero.
    Var v("v");
    MultiRamp A{2 * v, {6 * v, 10 * v}, {3, 2}};
    CHECK(A.mod(2), "mod pure-carry symbolic strides");
    for (const Expr &s : A.strides) {
        auto c = as_const_int(simplify(s));
        CHECK(c && *c == 0, "sym-stride mod stride = 0");
    }
    auto b = as_const_int(simplify(A.base));
    CHECK(b && *b == 0, "sym-stride mod base = 0");
}

void check_mod_rejects_non_multiramp() {
    // ramp(0,1,5)%2 = [0,1,0,1,0], not a multiramp.
    MultiRamp A{0, {1}, {5}};
    CHECK(!A.mod(2), "should reject ramp(0,1,5)%2");
}

// ---- End-to-end is_multiramp tests --------------------------------------

void check_recognize_1d_ramp() {
    Expr e = Ramp::make(Expr(0), Expr(2), 4);
    Scope<Expr> scope;
    MultiRamp m;
    CHECK(is_multiramp(e, scope, &m), "recognize 1D ramp");
    if (m.lanes.size() == 1) {
        CHECK(m.lanes[0] == 4, "1D lanes");
    }
}

void check_recognize_nested_ramp() {
    // ramp(ramp(0,1,2), broadcast(100,2), 3) -> strides [1,100], lanes [2,3].
    Expr inner = Ramp::make(Expr(0), Expr(1), 2);
    Expr e = Ramp::make(inner, Broadcast::make(Expr(100), 2), 3);
    Scope<Expr> scope;
    MultiRamp m;
    CHECK(is_multiramp(e, scope, &m), "recognize nested ramp");
    if (m.lanes.size() == 2) {
        CHECK(m.lanes[0] == 2 && m.lanes[1] == 3, "nested ramp lanes");
    }
}

void check_matches_expr() {
    Expr x = Variable::make(Int(32), "x");
    Expr y = Variable::make(Int(32), "y");
    std::vector<MultiRamp> ms = {
        MultiRamp(x, {1}, {8}),
        MultiRamp(x, {1, 100}, {2, 3}),
        MultiRamp(x, {1, 0, y}, {4, 2, 3}),
        MultiRamp(x, {0, 1}, {2, 4}),
    };
    for (const MultiRamp &m : ms) {
        CHECK(m.matches_expr(m.to_expr()), "matches its own to_expr");
    }
    const MultiRamp &m = ms[1];
    Expr inner = Ramp::make(x, Expr(1), 2);
    CHECK(!m.matches_expr(Ramp::make(inner, Broadcast::make(Expr(101), 2), 3)), "other stride");
    CHECK(!m.matches_expr(Ramp::make(Ramp::make(y, Expr(1), 2), Broadcast::make(Expr(100), 2), 3)), "other base");
    CHECK(!m.matches_expr(Ramp::make(Ramp::make(x, Expr(1), 3), Broadcast::make(Expr(100), 3), 2)), "other lanes");
    Expr r = Ramp::make(Expr(0), Expr(1), 6);
    Expr spelled = Broadcast::make(x, 6) + r % 2 + (r / 2) * 100;
    CHECK(!m.matches_expr(spelled), "other spelling");
    CHECK(!m.matches_expr(x), "scalar");
}

void check_recognize_add() {
    Expr a = Ramp::make(Expr(0), Expr(1), 6);
    Expr inner = Ramp::make(Expr(0), Expr(2), 2);
    Expr b = Ramp::make(inner, Broadcast::make(Expr(100), 2), 3);
    Expr sum = Add::make(a, b);
    Scope<Expr> scope;
    MultiRamp m;
    CHECK(is_multiramp(sum, scope, &m), "recognize add of two multiramps");
}

void check_recognize_div_const() {
    Expr e = Div::make(Ramp::make(Expr(0), Expr(2), 6),
                       Broadcast::make(Expr(4), 6));
    Scope<Expr> scope;
    MultiRamp m;
    CHECK(is_multiramp(e, scope, &m), "recognize ramp/const");
    CHECK_SEQ_LIT(expand(m), "recognized div values", 0, 0, 1, 1, 2, 2);
}

void check_recognize_mod_const() {
    Expr e = Mod::make(Ramp::make(Expr(0), Expr(1), 6),
                       Broadcast::make(Expr(2), 6));
    Scope<Expr> scope;
    MultiRamp m;
    CHECK(is_multiramp(e, scope, &m), "recognize ramp%const");
    CHECK_SEQ_LIT(expand(m), "recognized mod values", 0, 1, 0, 1, 0, 1);
}

void check_recognize_div_symbolic_strides() {
    // (2*x) + ramp(0, 4, 4), divided by 2. Numerator has symbolic base, const
    // strides that are multiples of 2.
    Var x("x");
    Expr num = Broadcast::make(2 * x, 4) + Ramp::make(Expr(0), Expr(4), 4);
    Expr e = Div::make(num, Broadcast::make(Expr(2), 4));
    Scope<Expr> scope;
    MultiRamp m;
    CHECK(is_multiramp(e, scope, &m), "recognize symbolic-strides div");
    if (m.strides.size() == 1) {
        auto s = as_const_int(simplify(m.strides[0]));
        CHECK(s && *s == 2, "symbolic-strides div stride = 2");
    }
}

// ---- Reordering and shuffle_from_permuted -------------------------------

void check_reorder() {
    // Swap the two dims of a 2D multiramp.
    // base 0, strides [1, 10], lanes [2, 3]:   0,  1, 10, 11, 20, 21
    // reordered [1, 0] -> strides [10, 1], lanes [3, 2]:  0, 10, 20,  1, 11, 21
    MultiRamp A{0, {1, 10}, {2, 3}};
    MultiRamp R = A;
    R.reorder({1, 0});
    CHECK(R.lanes.size() == 2, "reordered dims");
    if (R.lanes.size() == 2) {
        CHECK(R.lanes[0] == 3 && R.lanes[1] == 2, "reordered lane counts");
        auto s0 = as_const_int(simplify(R.strides[0]));
        auto s1 = as_const_int(simplify(R.strides[1]));
        CHECK(s0 && *s0 == 10, "reordered stride 0");
        CHECK(s1 && *s1 == 1, "reordered stride 1");
    }
    CHECK_SEQ_LIT(expand(R), "reordered values", 0, 10, 20, 1, 11, 21);
}

void check_shuffle_from_permuted_2d() {
    // A has 2 dims; perm = [1, 0] swaps them. The shuffle takes the
    // permuted lane order back to the original lane order.
    MultiRamp A{0, {1, 10}, {2, 3}};
    MultiRamp P = A;
    P.reorder({1, 0});
    std::vector<int> idx = A.shuffle_from_permuted({1, 0});
    // For each output lane n (A's order), idx[n] is the input lane in P's
    // order that carries the same value.
    auto a_seq = expand(A);  // 0, 1, 10, 11, 20, 21
    auto p_seq = expand(P);  // 0, 10, 20, 1, 11, 21
    CHECK(idx.size() == a_seq.size(), "shuffle indices size");
    for (size_t n = 0; n < a_seq.size(); n++) {
        CHECK(p_seq[idx[n]] == a_seq[n], "shuffle restores original lane");
    }
    // And as a vector: [0, 3, 1, 4, 2, 5].
    std::vector<int> want = {0, 3, 1, 4, 2, 5};
    CHECK(idx == want, "shuffle indices match expected");
}

void check_shuffle_from_permuted_identity() {
    // perm = identity => indices = [0, 1, 2, ..., total_lanes-1].
    MultiRamp A{0, {1, 10, 100}, {2, 3, 4}};
    std::vector<int> idx = A.shuffle_from_permuted({0, 1, 2});
    for (size_t n = 0; n < idx.size(); n++) {
        CHECK((int)n == idx[n], "identity permutation indices");
    }
}

void check_shuffle_from_permuted_3d() {
    // 3D with cyclic permutation. Check by comparing expanded sequences.
    // base 0, strides [1, 4, 20], lanes [2, 3, 2]. Values:
    //   i_0 + 4*i_1 + 20*i_2 for (i_0, i_1, i_2) in [2)x[3)x[2).
    MultiRamp A{0, {1, 4, 20}, {2, 3, 2}};
    std::vector<int> perm = {2, 0, 1};  // outermost becomes innermost
    MultiRamp P = A;
    P.reorder(perm);
    std::vector<int> idx = A.shuffle_from_permuted(perm);
    auto a_seq = expand(A);
    auto p_seq = expand(P);
    CHECK(idx.size() == a_seq.size(), "3D shuffle size");
    for (size_t n = 0; n < a_seq.size(); n++) {
        CHECK(p_seq[idx[n]] == a_seq[n], "3D shuffle restores original");
    }
}

void check_shuffle_from_slice_2d() {
    // A has 2 dims, lanes [2, 3]. Slice dim 1 at pos 2 should yield lanes
    // [2]; the shuffle indices pick those lanes of A.
    MultiRamp A{0, {1, 10}, {2, 3}};
    MultiRamp S = A;
    S.slice(1, Expr(2));
    std::vector<int> idx = A.shuffle_from_slice(std::vector<int>{1}, std::vector<int>{2});
    auto a_seq = expand(A);  // 0, 1, 10, 11, 20, 21
    auto s_seq = expand(S);  // 20, 21
    CHECK(idx.size() == s_seq.size(), "slice shuffle size");
    for (size_t n = 0; n < s_seq.size(); n++) {
        CHECK(a_seq[idx[n]] == s_seq[n], "slice shuffle picks right lanes");
    }
    std::vector<int> want = {4, 5};
    CHECK(idx == want, "slice shuffle indices match expected");
}

void check_shuffle_from_slice_inner() {
    // Slice the innermost dim.
    MultiRamp A{0, {1, 10}, {2, 3}};
    MultiRamp S = A;
    S.slice(0, Expr(1));
    std::vector<int> idx = A.shuffle_from_slice(std::vector<int>{0}, std::vector<int>{1});
    auto a_seq = expand(A);  // 0, 1, 10, 11, 20, 21
    auto s_seq = expand(S);  // 1, 11, 21
    CHECK(idx.size() == s_seq.size(), "inner slice shuffle size");
    for (size_t n = 0; n < s_seq.size(); n++) {
        CHECK(a_seq[idx[n]] == s_seq[n], "inner slice picks right lanes");
    }
    std::vector<int> want = {1, 3, 5};
    CHECK(idx == want, "inner slice indices match expected");
}

void check_shuffle_from_slice_3d() {
    // 3D: strides [1, 4, 20], lanes [2, 3, 2]. Slice middle dim at pos 1.
    MultiRamp A{0, {1, 4, 20}, {2, 3, 2}};
    MultiRamp S = A;
    S.slice(1, Expr(1));
    std::vector<int> idx = A.shuffle_from_slice(std::vector<int>{1}, std::vector<int>{1});
    auto a_seq = expand(A);
    auto s_seq = expand(S);
    CHECK(idx.size() == s_seq.size(), "3D slice shuffle size");
    for (size_t n = 0; n < s_seq.size(); n++) {
        CHECK(a_seq[idx[n]] == s_seq[n], "3D slice picks right lanes");
    }
}

// ---- MultiRamp::mul ------------------------------------------------------

void check_mul_basic() {
    MultiRamp A{3, {1, 10}, {2, 3}};  // 3, 4, 13, 14, 23, 24
    A.mul(5);
    CHECK_SEQ_LIT(expand(A), "mul values", 15, 20, 65, 70, 115, 120);
}

// ---- MultiRamp::operator== ----------------------------------------------

void check_equality_same() {
    MultiRamp A{0, {1, 10}, {2, 3}};
    Expr e = simplify(A == A);
    CHECK(is_const_one(e), "multiramp equals itself");
}

void check_equality_different() {
    MultiRamp A{0, {1, 10}, {2, 3}};
    MultiRamp B{0, {1, 10}, {3, 2}};  // same total lanes, different shape
    // A.to_expr() == [0,1,10,11,20,21], B.to_expr() = [0,1,2,10,11,12];
    // so they are not equal in every lane.
    Expr e = simplify(A == B);
    CHECK(is_const_zero(e), "different multiramps compare false");
}

void check_equality_scalar() {
    MultiRamp A{42, {}, {}};
    MultiRamp B{42, {}, {}};
    MultiRamp C{7, {}, {}};
    CHECK(is_const_one(simplify(A == B)), "scalar multiramp equality");
    CHECK(is_const_zero(simplify(A == C)), "scalar multiramp inequality");
}

// ---- MultiRamp::alias_free_slice ----------------------------------------

void check_alias_free_slice_all_unique() {
    // All lanes of the returned slice should be unique.
    MultiRamp A{5, {1, 16}, {4, 3}};  // clearly alias-free
    auto peeled = A.alias_free_slice();
    CHECK(peeled.empty(), "fully alias-free: nothing peeled");
    auto seq = expand(A);
    std::set<int> unique(seq.begin(), seq.end());
    CHECK(unique.size() == seq.size(), "slice lanes are unique");
}

void check_alias_free_slice_peels_zero_stride() {
    // Stride-zero inner dim must be peeled.
    MultiRamp A{0, {0, 1}, {4, 5}};
    auto peeled = A.alias_free_slice();
    CHECK(peeled.size() == 1, "peeled the stride-zero dim");
    if (peeled.size() == 1) {
        CHECK(peeled[0].dim == 0 && peeled[0].lanes == 4,
              "peeled the right dim");
        CHECK(is_const_zero(peeled[0].stride), "peeled dim had stride zero");
    }
    // Remaining is {base=0, strides=[1], lanes=[5]} — unique.
    auto seq = expand(A);
    std::set<int> unique(seq.begin(), seq.end());
    CHECK(unique.size() == seq.size(), "remaining slice is unique");
}

void check_alias_free_slice_degenerate() {
    // A 1-dim ramp with stride zero: only dim is a duplication. It should
    // be peeled, leaving *this as a 0-dim scalar.
    MultiRamp A{7, {0}, {4}};
    auto peeled = A.alias_free_slice();
    CHECK(peeled.size() == 1, "peeled the only dim");
    CHECK(A.dimensions() == 0, "remaining is scalar");
    auto seq = expand(A);
    CHECK(seq.size() == 1 && seq[0] == 7, "scalar lane is base");
}

// ---- MultiRamp::rotate_stride_one_innermost -----------------------------

void check_rotate_stride_one_innermost() {
    // Stride-1 dim not innermost: rotating should produce a MultiRamp
    // whose expand, when transposed with cols = total / A, matches the
    // original expand.
    MultiRamp A{0, {10, 1}, {3, 4}};  // [0,10,20,1,11,21,2,12,22,3,13,23]
    auto orig = expand(A);
    int a = A.rotate_stride_one_innermost();
    CHECK(a > 0, "rotated (stride-1 was not innermost)");
    auto rotated = expand(A);
    // Per the header: make_transpose(rotated, total/a) recovers orig.
    // make_transpose(v, cols): output[j*rows + i] = v[i*cols + j], with
    // rows = v.size()/cols.
    int cols = (int)rotated.size() / a;
    int rows = a;
    std::vector<int> roundtrip(rotated.size());
    for (int j = 0; j < cols; j++) {
        for (int i = 0; i < rows; i++) {
            roundtrip[j * rows + i] = rotated[i * cols + j];
        }
    }
    CHECK_SEQ(roundtrip, orig, "rotate + transpose = identity");
}

void check_rotate_stride_one_innermost_noop() {
    // Stride-1 already innermost: no-op.
    MultiRamp A{0, {1, 10}, {3, 4}};
    auto before = expand(A);
    int a = A.rotate_stride_one_innermost();
    CHECK(a == 0, "no-op when stride-1 already innermost");
    CHECK_SEQ(expand(A), before, "unchanged");
}

// ---- is_multiramp round-trip --------------------------------------------

void check_roundtrip(const MultiRamp &mr, const char *msg) {
    Expr e = mr.to_expr();
    MultiRamp parsed;
    Scope<Expr> scope;
    if (e.type().is_vector()) {
        CHECK(is_multiramp(e, scope, &parsed), msg);
        if (parsed.dimensions() > 0 || mr.dimensions() > 0) {
            auto got = expand(parsed);
            auto want = expand(mr);
            CHECK_SEQ(got, want, msg);
        }
    }
}

void check_roundtrips() {
    check_roundtrip(MultiRamp{0, {1}, {4}}, "1D ramp roundtrip");
    check_roundtrip(MultiRamp{7, {1, 10}, {2, 3}}, "2D ramp roundtrip");
    check_roundtrip(MultiRamp{0, {1, 10, 100}, {2, 3, 2}}, "3D ramp roundtrip");
    check_roundtrip(MultiRamp{0, {0, 1}, {4, 3}}, "stride-zero dim roundtrip");
}

void check_reject_non_multiramp_sum() {
    // [0,1,2,100,101,102] + [0,2,100,102,200,202] = sum with shape conflict.
    Expr a_inner = Ramp::make(Expr(0), Expr(1), 3);
    Expr a = Ramp::make(a_inner, Broadcast::make(Expr(100), 3), 2);
    Expr b_inner = Ramp::make(Expr(0), Expr(2), 2);
    Expr b = Ramp::make(b_inner, Broadcast::make(Expr(100), 2), 3);
    Expr sum = Add::make(a, b);
    Scope<Expr> scope;
    MultiRamp m;
    CHECK(!is_multiramp(sum, scope, &m), "reject coprime-shape add");
}

// ---- Shuffles ------------------------------------------------------------

// Mirror Shuffle::make_transpose: view v as a row-major matrix with `cols`
// columns and transpose it.
std::vector<int> transpose_vec(const std::vector<int> &v, int cols) {
    int rows = (int)v.size() / cols;
    std::vector<int> result(v.size());
    for (int j = 0; j < cols; j++) {
        for (int i = 0; i < rows; i++) {
            result[j * rows + i] = v[i * cols + j];
        }
    }
    return result;
}

// A mask whose strides are the prefix products of its lane counts, in some
// order, is a permutation of the lanes. Build one from a dim order.
MultiRamp permutation_mask(const std::vector<int> &shape, const std::vector<int> &order,
                           Type t) {
    std::vector<int64_t> flat(shape.size());
    int64_t s = 1;
    for (size_t i = 0; i < shape.size(); i++) {
        flat[i] = s;
        s *= shape[i];
    }
    std::vector<Expr> strides;
    std::vector<int> lanes;
    for (int d : order) {
        strides.push_back(make_const(t, flat[d]));
        lanes.push_back(shape[d]);
    }
    return MultiRamp(make_zero(t), strides, lanes);
}

// Apply a mask the slow way, for comparison.
std::vector<int> apply_mask(const std::vector<int> &v, const MultiRamp &mask) {
    std::vector<int> result;
    for (int i : expand(mask)) {
        result.push_back(v[i]);
    }
    return result;
}

void check_shuffle_case(const MultiRamp &m, const std::vector<int> &shape,
                        const std::vector<int> &order, const char *msg) {
    MultiRamp a = m;
    MultiRamp mask = permutation_mask(shape, order, Int(32));
    auto want = apply_mask(expand(a), mask);
    if (!a.shuffle(mask)) {
        printf("FAIL: %s: shuffle returned false\n", msg);
        failures++;
        return;
    }
    check_seq(expand(a), want, msg, __LINE__);
}

void check_shuffles() {
    // The two-dimensional transpose the wmma pass does to an operand tile.
    check_shuffle_case(MultiRamp{0, {1, 64}, {16, 16}}, {16, 16}, {1, 0},
                       "transpose of a 2D tile");
    // A transpose that falls inside a dim, so it has to be split.
    check_shuffle_case(MultiRamp{0, {1}, {8}}, {4, 2}, {1, 0},
                       "transpose splitting a dim");
    // A permutation whose dims collapse to something coarser than the
    // multiramp's, so both shapes need refining before they line up.
    check_shuffle_case(MultiRamp{0, {1, 10, 100}, {2, 2, 3}}, {2, 2, 3}, {2, 0, 1},
                       "permutation needing a common refinement");
    // A broadcast dim has stride zero, which never merges with its neighbour.
    check_shuffle_case(MultiRamp{0, {1, 64, 0}, {16, 16, 16}}, {16, 256}, {1, 0},
                       "transpose of a broadcast tile");
}

void check_shuffle_rejects_gather() {
    // Strides that aren't the prefix products of the lane counts don't
    // describe a permutation.
    MultiRamp A{0, {1, 100}, {4, 4}};
    MultiRamp mask{0, {1, 2}, {4, 4}};
    CHECK(!A.shuffle(mask), "shuffle rejects a non-permutation mask");
}

void check_shuffle_rejects_coprime_shapes() {
    // Lane counts of 3 and 2 innermost have no common refinement.
    MultiRamp A{0, {1, 100}, {2, 3}};
    MultiRamp mask = permutation_mask({3, 2}, {1, 0}, Int(32));
    CHECK(!A.shuffle(mask), "shuffle rejects coprime shapes");
}

void check_shuffle_rejects_wrong_size() {
    MultiRamp A{0, {1, 100}, {4, 4}};
    MultiRamp mask = permutation_mask({2, 2}, {1, 0}, Int(32));
    CHECK(!A.shuffle(mask), "shuffle rejects a mask of the wrong size");
}

void check_recognize_transpose_shuffle() {
    Expr e = Shuffle::make_transpose(Ramp::make(Expr(0), Expr(1), 12), 4);
    Scope<Expr> scope;
    MultiRamp m;
    CHECK(is_multiramp(e, scope, &m), "recognize a transpose shuffle");
    std::vector<int> in(12);
    std::iota(in.begin(), in.end(), 0);
    CHECK_SEQ(expand(m), transpose_vec(in, 4), "transpose shuffle values");
}

void check_recognize_reshaping_shuffle() {
    // A shuffle of a 1D ramp whose lane indices are themselves a multiramp is
    // a reshaping of the ramp rather than an arbitrary gather. Indices
    // [0,2,4,6,1,3,5,7] have shape (4,2) and strides (2,1).
    Expr r = Ramp::make(Expr(0), Expr(3), 8);
    Expr e = Shuffle::make({r}, {0, 2, 4, 6, 1, 3, 5, 7});
    Scope<Expr> scope;
    MultiRamp m;
    CHECK(is_multiramp(e, scope, &m), "recognize a reshaping shuffle");
    CHECK_SEQ_LIT(expand(m), "reshaping shuffle values",
                  0, 6, 12, 18, 3, 9, 15, 21);
}

void check_reject_gather_shuffle() {
    // Lane indices that aren't a multiramp really are a gather.
    Expr r = Ramp::make(Expr(0), Expr(3), 8);
    Expr e = Shuffle::make({r}, {0, 3, 1, 7, 2, 5, 4, 6});
    Scope<Expr> scope;
    MultiRamp m;
    CHECK(!is_multiramp(e, scope, &m), "reject a gather shuffle");
}

// ---- is_load_of_multiramp ------------------------------------------------

Expr make_test_load(int lanes) {
    return Load::make(Int(16, lanes), "buf", Ramp::make(Expr(0), Expr(1), lanes));
}

void check_load_under_cast_and_broadcast() {
    // A broadcast of a load is a load at a stride-zero outer dim.
    Expr e = Broadcast::make(Cast::make(Int(32, 4), make_test_load(4)), 3);
    Scope<Expr> scope;
    MultiRamp m;
    const Load *load = is_load_of_multiramp(e, scope, &m);
    CHECK(load && load->name == "buf", "see through cast and broadcast");
    if (load) {
        CHECK_SEQ_LIT(expand(m), "broadcast load addresses",
                      0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3);
    }
}

void check_load_under_shuffle() {
    // Permuting the loaded values permutes the addresses loaded from.
    Expr e = Shuffle::make_transpose(make_test_load(4), 2);
    Scope<Expr> scope;
    MultiRamp m;
    const Load *load = is_load_of_multiramp(e, scope, &m);
    CHECK(load && load->name == "buf", "see through a lane permutation");
    if (load) {
        CHECK_SEQ_LIT(expand(m), "permuted load addresses", 0, 2, 1, 3);
    }
}

void check_reject_non_load() {
    Scope<Expr> scope;
    MultiRamp m;
    CHECK(!is_load_of_multiramp(Ramp::make(Expr(0), Expr(1), 4), scope, &m),
          "reject an Expr with no load underneath");
}

}  // namespace

int main(int argc, char **argv) {
    check_add_refinable_shapes();
    check_add_same_shape();
    check_add_incompatible_shapes();
    check_add_cancels_to_zero();
    check_add_scaled_outer();

    check_div_pure_carry_const();
    check_div_symbolic_strides();
    check_div_merges_adjacent_pure_carry();
    check_div_with_split();
    check_div_split_with_symbolic_stride();
    check_div_rejects_non_multiramp();
    check_div_rejects_unaligned_base();
    check_div_rejects_symbolic_denominator();
    check_div_mod_unaligned_base();
    check_div_mod_negative_strides();
    check_div_mod_symbolic_base_alignment();

    check_mod_basic();
    check_mod_with_split();
    check_mod_symbolic_strides();
    check_mod_rejects_non_multiramp();

    check_recognize_1d_ramp();
    check_recognize_nested_ramp();
    check_matches_expr();
    check_recognize_add();
    check_recognize_div_const();
    check_recognize_mod_const();
    check_recognize_div_symbolic_strides();
    check_reorder();
    check_shuffle_from_permuted_2d();
    check_shuffle_from_permuted_identity();
    check_shuffle_from_permuted_3d();
    check_shuffle_from_slice_2d();
    check_shuffle_from_slice_inner();
    check_shuffle_from_slice_3d();
    check_mul_basic();
    check_equality_same();
    check_equality_different();
    check_equality_scalar();
    check_alias_free_slice_all_unique();
    check_alias_free_slice_peels_zero_stride();
    check_alias_free_slice_degenerate();
    check_rotate_stride_one_innermost();
    check_rotate_stride_one_innermost_noop();
    check_roundtrips();
    check_reject_non_multiramp_sum();

    check_shuffles();
    check_shuffle_rejects_gather();
    check_shuffle_rejects_coprime_shapes();
    check_shuffle_rejects_wrong_size();

    check_recognize_transpose_shuffle();
    check_recognize_reshaping_shuffle();
    check_reject_gather_shuffle();

    check_load_under_cast_and_broadcast();
    check_load_under_shuffle();
    check_reject_non_load();

    // Wrapping narrow integer types can wrap across a k-bucket boundary, so
    // MultiRamp::div and MultiRamp::mod must reject them.
    {
        Expr u8_ramp = Ramp::make(make_const(UInt(8), 252), make_const(UInt(8), 2), 4);
        MultiRamp mr;
        CHECK(!is_multiramp(u8_ramp / Broadcast::make(make_const(UInt(8), 4), 4),
                            Scope<Expr>::empty_scope(), &mr),
              "div rejects wrapping uint8 ramp");
        CHECK(!is_multiramp(u8_ramp % Broadcast::make(make_const(UInt(8), 4), 4),
                            Scope<Expr>::empty_scope(), &mr),
              "mod rejects wrapping uint8 ramp");
    }

    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    printf("Success!\n");
    return 0;
}
