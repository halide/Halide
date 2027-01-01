#include "Halide.h"

#include <cstdio>
#include <iostream>
#include <vector>

using namespace Halide;
using namespace Halide::Internal;

namespace {

int failures = 0;

void check(bool cond, const char *msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        failures++;
    }
}

Expr make_load(const std::string &name, Type elem_t, const Expr &index) {
    int lanes = index.type().lanes();
    return Load::make(elem_t.with_lanes(lanes), name, index);
}

// Build a canonical [K, N, M] (innermost first) MultiRamp index.
Expr make_3d_index(const Expr &base, const Expr &sk, const Expr &sn, const Expr &sm,
                   int K, int N, int M) {
    return MultiRamp(base, {sk, sn, sm}, {K, N, M}).to_expr();
}

void test_extract_lanes() {
    Expr x = Variable::make(Int(32), "x");
    Expr s = Variable::make(Int(32), "s");

    // Non-uniform slice of a 1D Ramp splits into contiguous sub-ramps.
    Expr r32 = Ramp::make(x, 1, 32);
    Expr r_slice = extract_lanes(r32, {0, 1, 2, 3, 16, 17, 18, 19});
    Expr r_expected = Shuffle::make_concat({Ramp::make(x, 1, 4), Ramp::make(x + 16, 1, 4)});
    check(equal(r_slice, r_expected), "extract_lanes on 1D Ramp non-uniform slice");

    // Repeated sub-ramp slice uses Shuffle::make_broadcast.
    Expr r_rep = extract_lanes(r32, {0, 1, 2, 3, 0, 1, 2, 3});
    check(equal(r_rep, Shuffle::make_broadcast(Ramp::make(x, 1, 4), 2)),
          "extract_lanes on 1D Ramp repeated slice");

    // Pushing Load inside a Shuffle when all input lanes are used keeps dense sub-loads.
    Expr load32 = make_load("A", Int(8), r32);
    Expr load_slice = extract_lanes(load32, {0, 1, 2, 3, 16, 17, 18, 19});
    Expr load_expected = Shuffle::make_concat({make_load("A", Int(8), Ramp::make(x, 1, 4)),
                                               make_load("A", Int(8), Ramp::make(x + 16, 1, 4))});
    check(equal(load_slice, load_expected), "extract_lanes pushes Load into full-coverage Shuffle");

    // Opaque vector variable index does not push Load inside Shuffle (no unreferenced loads).
    Expr idx_var = Variable::make(Int(32, 8), "idx");
    Expr gather = make_load("lut", Int(8), idx_var);
    Expr gather_slice = extract_lanes(gather, {0, 2, 4, 6});
    check(gather_slice.as<Load>() != nullptr && gather_slice.type() == Int(8, 4),
          "extract_lanes keeps gather Load intact for partial variable slice");

    // Nested Ramp slice across broadcast inner dim gives identical slices.
    Expr a_idx = make_3d_index(x, 1, 0, s, 8, 2, 2);
    std::vector<int> a_lo = {0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23};
    std::vector<int> a_hi = {8, 9, 10, 11, 12, 13, 14, 15, 24, 25, 26, 27, 28, 29, 30, 31};
    check(equal(extract_lanes(a_idx, a_lo), extract_lanes(a_idx, a_hi)),
          "extract_lanes on nested MultiRamp [K, N, M] with zero N-stride");

    // dynamic_shuffle slices only its index argument and preserves the table.
    Expr table = Variable::make(Int(8, 16), "tbl");
    Expr b_var = Variable::make(Int(8, 16), "b");
    Expr b_bcast = Broadcast::make(b_var, 2);
    Expr lut_call = Call::make(Int(8, 32), Call::dynamic_shuffle,
                               {table, b_bcast, 0, 15}, Call::PureIntrinsic);
    std::vector<int> b_lo = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    std::vector<int> b_hi = {16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};
    Expr lut_lo = extract_lanes(lut_call, b_lo);
    Expr lut_hi = extract_lanes(lut_call, b_hi);
    Expr lut_expected = Call::make(Int(8, 16), Call::dynamic_shuffle,
                                   {table, b_var, 0, 15}, Call::PureIntrinsic);
    check(equal(lut_lo, lut_expected) && equal(lut_hi, lut_expected),
          "extract_lanes slices dynamic_shuffle indices while preserving table");

    // Impure lanewise call must not duplicate side effects when lanes repeat.
    Expr impure = Call::make(Int(8, 8), "side_effect_fn", {Variable::make(Int(8, 8), "v")}, Call::Extern);
    Expr impure_dup = extract_lanes(impure, {0, 0, 1, 1});
    check(impure_dup.as<Shuffle>() != nullptr && equal(impure_dup.as<Shuffle>()->vectors[0], impure),
          "extract_lanes does not duplicate impure calls");

    // Shared subexpressions via Let produce graph-equal slices without CSE name drift.
    Expr masked = Call::make(Int(8, 32), Call::bitwise_and,
                             {b_bcast, Broadcast::make(make_const(Int(8), 15), 32)},
                             Call::PureIntrinsic);
    Expr with_let = Let::make("t", masked, Variable::make(Int(8, 32), "t") + Variable::make(Int(8, 32), "t"));
    check(graph_equal(extract_lanes(with_let, b_lo), extract_lanes(with_let, b_hi)),
          "extract_lanes through Let produces graph-equal slices");
}

void test_match_multiramp_loads() {
    Expr base_a = Variable::make(Int(32), "base_a");
    Expr base_b = Variable::make(Int(32), "base_b");
    Expr lda = Variable::make(Int(32), "lda");
    Expr ldb = Variable::make(Int(32), "ldb");

    // 16 x 16 x 16 fp16 -> fp32 matmul (WMMA-like shape) with A row-major and B col-major.
    Expr a_load = make_load("A", Float(16), make_3d_index(base_a, 1, 0, lda, 16, 16, 16));
    Expr b_load = make_load("B", Float(16), make_3d_index(base_b, 1, ldb, 0, 16, 16, 16));
    Expr prod = Cast::make(Float(32, 4096), a_load) * Cast::make(Float(32, 4096), b_load);
    Expr red = VectorReduce::make(VectorReduce::Add, prod, 256);

    MatmulMatch m = match_matmul_vector_reduce(red.as<VectorReduce>(), 16, 16,
                                               Scope<Expr>::empty_scope(), /*require_loads=*/true);
    check((bool)m, "16x16x16 fp16 MultiRamp load match");
    check(m.M == 16 && m.N == 16 && m.K == 16, "16x16x16 dimensions");
    check(m.a.load && m.a.load->name == "A" && m.a.expr.type() == Float(16, 256), "16x16x16 A operand");
    check(m.b.load && m.b.load->name == "B" && m.b.expr.type() == Float(16, 256), "16x16x16 B operand");
    check(m.a.strides.size() == 3 && is_const_one(m.a.strides[0]) && is_const_zero(m.a.strides[1]) && equal(m.a.strides[2], lda),
          "16x16x16 A strides");
    check(m.b.strides.size() == 3 && is_const_one(m.b.strides[0]) && equal(m.b.strides[1], ldb) && is_const_zero(m.b.strides[2]),
          "16x16x16 B strides");

    // Swapped product order (B * A) with Broadcast outside Cast (bf16 -> f32).
    Expr a_bf = Broadcast::make(Cast::make(Float(32, 8), make_load("A", BFloat(16), Ramp::make(base_a, 1, 8))), 4);
    Expr b_bf = Cast::make(Float(32, 32), make_load("B", BFloat(16), make_3d_index(base_b, 1, ldb, 0, 8, 2, 2)));
    Expr red_swapped = VectorReduce::make(VectorReduce::Add, b_bf * a_bf, 4);
    MatmulMatch ms = match_matmul_vector_reduce(red_swapped.as<VectorReduce>(), 2, 2,
                                                Scope<Expr>::empty_scope(), /*require_loads=*/true);
    check((bool)ms && ms.K == 8, "2x2x8 bf16 swapped MultiRamp match");
    check(ms.a.load && ms.a.load->name == "A" && ms.a.expr.type() == BFloat(16, 16), "swapped A is bf16x16");
    check(ms.b.load && ms.b.load->name == "B" && ms.b.expr.type() == BFloat(16, 16), "swapped B is bf16x16");

    // Rectangular 4 x 2 x 8 mixed-sign u8 * i8 -> i32 via widening_mul.
    Expr a_u8 = make_load("A", UInt(8), make_3d_index(base_a, 1, 0, lda, 8, 2, 4));
    Expr b_i8 = make_load("B", Int(8), make_3d_index(base_b, 1, ldb, 0, 8, 2, 4));
    Expr wmul = Cast::make(Int(32, 64), widening_mul(a_u8, b_i8));
    Expr red_rect = VectorReduce::make(VectorReduce::Add, wmul, 8);
    MatmulMatch mr = match_matmul_vector_reduce(red_rect.as<VectorReduce>(), 4, 2);
    check((bool)mr && mr.M == 4 && mr.N == 2 && mr.K == 8, "4x2x8 mixed-sign match");
    check(mr.a.expr.type() == UInt(8, 32) && mr.b.expr.type() == Int(8, 16), "4x2x8 operand types and widths");
}

void test_match_computed_register_operands() {
    // Post-FlattenNestedRamps shuffles + lane-wise computed operands with
    // unsafe_promise_clamped and dynamic_shuffle.
    Expr a0 = Variable::make(Int(8, 8), "a0");
    Expr a1 = Variable::make(Int(8, 8), "a1");
    Expr a32 = Shuffle::make_concat({Broadcast::make(a0, 2), Broadcast::make(a1, 2)});

    Expr b16 = Variable::make(UInt(8, 16), "b16");
    Expr b32 = Broadcast::make(b16, 2);
    Expr nibble = Cast::make(Int(8, 32), b32 & make_const(UInt(8, 32), 15)) - make_const(Int(8, 32), 8);
    Expr clamped = Call::make(Int(8, 32), Call::unsafe_promise_clamped,
                              {nibble, make_const(Int(8), -8), make_const(Int(8), 7)},
                              Call::PureIntrinsic);
    Expr red = VectorReduce::make(VectorReduce::Add, Cast::make(Int(32, 32), widening_mul(a32, clamped)), 4);

    // Must fail when require_loads is true.
    MatmulMatch load_only = match_matmul_vector_reduce(red.as<VectorReduce>(), 2, 2,
                                                       Scope<Expr>::empty_scope(), /*require_loads=*/true);
    check(!load_only, "require_loads rejects computed register operands");

    // Must succeed in general mode and reduce both operands to 16 lanes.
    MatmulMatch m = match_matmul_vector_reduce(red.as<VectorReduce>(), 2, 2);
    check((bool)m && m.M == 2 && m.N == 2 && m.K == 8, "2x2x8 computed operand match");
    check(equal(m.a.expr, Shuffle::make_concat({a0, a1})), "2x2x8 A collapsed to concat(a0, a1)");
    Expr expected_b = Call::make(
        Int(8, 16), Call::unsafe_promise_clamped,
        {Cast::make(Int(8, 16), b16 & make_const(UInt(8, 16), 15)) - make_const(Int(8, 16), 8),
         make_const(Int(8), -8), make_const(Int(8), 7)},
        Call::PureIntrinsic);
    check(equal(m.b.expr, expected_b), "2x2x8 B collapsed through unsafe_promise_clamped");

    // dynamic_shuffle codebook operand.
    Expr table = Variable::make(Int(8, 16), "lut");
    Expr lut32 = Call::make(Int(8, 32), Call::dynamic_shuffle,
                            {table, Cast::make(Int(8, 32), b32 & make_const(UInt(8, 32), 15)), 0, 15},
                            Call::PureIntrinsic);
    Expr red_lut = VectorReduce::make(VectorReduce::Add, Cast::make(Int(32, 32), widening_mul(a32, lut32)), 4);
    MatmulMatch mlut = match_matmul_vector_reduce(red_lut.as<VectorReduce>(), 2, 2);
    check((bool)mlut && mlut.b.expr.type() == Int(8, 16), "2x2x8 dynamic_shuffle operand match");

    // Negative: B depends on both row and col (all 32 lanes distinct).
    Expr bad_b = Variable::make(Int(8, 32), "bad_b");
    Expr red_bad = VectorReduce::make(VectorReduce::Add, Cast::make(Int(32, 32), widening_mul(a32, bad_b)), 4);
    check(!match_matmul_vector_reduce(red_bad.as<VectorReduce>(), 2, 2),
          "rejects operand that depends on both M and N");

    // Negative: impure extern operand must not be deduplicated.
    Expr impure_b = Call::make(Int(8, 32), "impure_fn", {Broadcast::make(b16, 2)}, Call::Extern);
    Expr red_impure = VectorReduce::make(VectorReduce::Add, Cast::make(Int(32, 32), widening_mul(a32, impure_b)), 4);
    check(!match_matmul_vector_reduce(red_impure.as<VectorReduce>(), 2, 2),
          "rejects impure operand");

    // Negative: lossy/sign-changing cast around widening_mul (u32(widening_mul(i8, i8))).
    Expr bad_cast = VectorReduce::make(VectorReduce::Add, Cast::make(UInt(32, 32), widening_mul(a32, clamped)), 4);
    check(!match_matmul_vector_reduce(bad_cast.as<VectorReduce>(), 2, 2),
          "rejects non-lossless cast around widening_mul");
}

}  // namespace

int main(int argc, char **argv) {
    test_extract_lanes();
    test_match_multiramp_loads();
    test_match_computed_register_operands();

    if (failures) {
        printf("%d tests failed\n", failures);
        return 1;
    }
    printf("Success!\n");
    return 0;
}
