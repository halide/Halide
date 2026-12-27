#include "ExprInterpreter.h"
#include "Halide.h"

using namespace Halide;
using namespace Halide::Internal;

void test_scalar_equivalence() {
    ExprInterpreter interp;

    // 1. Integer scalar math equivalence
    auto math_test_int = [](const auto &x, const auto &y) {
        // Keeps values positive to align C++ truncation division with Halide's Euclidean division
        return (x + y) * (x - y) + (x / y) + (x % y);
    };

    int32_t cx = 42, cy = 5;
    int32_t c_res = math_test_int(cx, cy);

    Expr hx = Expr(cx), hy = Expr(cy);
    Expr h_ast = math_test_int(hx, hy);

    auto eval_res = interp.eval(h_ast);
    internal_assert(eval_res.type.is_int() && eval_res.type.bits() == 32 && eval_res.type.lanes() == 1);
    internal_assert(std::get<int64_t>(eval_res.lanes[0]) == c_res)
        << "Integer scalar evaluation mismatch. Expected: " << c_res
        << ", Got: " << std::get<int64_t>(eval_res.lanes[0]);

    // 2. Float scalar math equivalence
    using Halide::sin;
    using std::sin;
    auto math_test_float = [](const auto &x, const auto &y) {
        return (x * y) - sin(x / (y + 1.0f));
    };

    float fx = 3.14f, fy = 2.0f;
    float f_res = math_test_float(fx, fy);

    Expr hfx = Expr(fx), hfy = Expr(fy);
    Expr hf_ast = math_test_float(hfx, hfy);

    auto eval_f_res = interp.eval(hf_ast);
    internal_assert(eval_f_res.type.is_float() && eval_f_res.type.bits() == 32 && eval_f_res.type.lanes() == 1);

    double diff = std::abs(std::get<double>(eval_f_res.lanes[0]) - f_res);
    internal_assert(diff < 1e-5) << "Float scalar evaluation mismatch.";
}

void test_vector_operations() {
    ExprInterpreter interp;

    // 1. Ramp: create a vector <10, 13, 16, 19>
    Expr base = Expr(10);
    Expr stride = Expr(3);
    Expr ramp = Ramp::make(base, stride, 4);

    auto eval_ramp = interp.eval(ramp);
    internal_assert(eval_ramp.type.lanes() == 4);
    internal_assert(std::get<int64_t>(eval_ramp.lanes[0]) == 10);
    internal_assert(std::get<int64_t>(eval_ramp.lanes[1]) == 13);
    internal_assert(std::get<int64_t>(eval_ramp.lanes[2]) == 16);
    internal_assert(std::get<int64_t>(eval_ramp.lanes[3]) == 19);

    // 2. Broadcast: <5, 5, 5>
    Expr bc = Broadcast::make(Expr(5), 3);
    auto eval_bc = interp.eval(bc);
    internal_assert(eval_bc.type.lanes() == 3);
    internal_assert(std::get<int64_t>(eval_bc.lanes[0]) == 5);
    internal_assert(std::get<int64_t>(eval_bc.lanes[1]) == 5);
    internal_assert(std::get<int64_t>(eval_bc.lanes[2]) == 5);

    // 3. Shuffle: reverse the ramp -> <19, 16, 13, 10>
    Expr reversed = Shuffle::make({ramp}, {3, 2, 1, 0});
    auto eval_rev = interp.eval(reversed);
    internal_assert(eval_rev.type.lanes() == 4);
    internal_assert(std::get<int64_t>(eval_rev.lanes[0]) == 19);
    internal_assert(std::get<int64_t>(eval_rev.lanes[1]) == 16);
    internal_assert(std::get<int64_t>(eval_rev.lanes[2]) == 13);
    internal_assert(std::get<int64_t>(eval_rev.lanes[3]) == 10);

    // 4. VectorReduce: Sum the ramp -> 10 + 13 + 16 + 19 = 58
    Expr sum = VectorReduce::make(VectorReduce::Add, ramp, 1);
    auto eval_sum = interp.eval(sum);
    internal_assert(eval_sum.type.lanes() == 1);
    internal_assert(std::get<int64_t>(eval_sum.lanes[0]) == 58);

    // 5. Ramp of Ramp
    Expr ramp_of_ramp = Ramp::make(ramp, Broadcast::make(100, 4), 4);
    auto eval_ror = interp.eval(ramp_of_ramp);
    internal_assert(eval_ror.type.lanes() == 16);
    for (int i = 0; i < 4; ++i) {
        internal_assert(std::get<int64_t>(eval_ror.lanes[4 * i + 0]) == 100 * i + 10);
        internal_assert(std::get<int64_t>(eval_ror.lanes[4 * i + 1]) == 100 * i + 13);
        internal_assert(std::get<int64_t>(eval_ror.lanes[4 * i + 2]) == 100 * i + 16);
        internal_assert(std::get<int64_t>(eval_ror.lanes[4 * i + 3]) == 100 * i + 19);
    }

    // 6. Broadcast of Ramp
    Expr bc_of_ramp = Broadcast::make(ramp, 5);
    auto eval_bor = interp.eval(bc_of_ramp);
    internal_assert(eval_bor.type.lanes() == 20);
    for (int i = 0; i < 5; ++i) {
        internal_assert(std::get<int64_t>(eval_bor.lanes[4 * i + 0]) == 10);
        internal_assert(std::get<int64_t>(eval_bor.lanes[4 * i + 1]) == 13);
        internal_assert(std::get<int64_t>(eval_bor.lanes[4 * i + 2]) == 16);
        internal_assert(std::get<int64_t>(eval_bor.lanes[4 * i + 3]) == 19);
    }
}

void test_let_and_scoping() {
    ExprInterpreter interp;

    // Test: let x = 42 in (let x = x + 8 in x * 2)
    // Inner scoping should shadow outer scoping and evaluate cleanly
    Expr var_x = Variable::make(Int(32), "x");
    Expr inner_let = Let::make("x", var_x + Expr(8), var_x * Expr(2));
    Expr outer_let = Let::make("x", Expr(42), inner_let);

    auto res = interp.eval(outer_let);
    internal_assert(res.type.is_int() && res.type.lanes() == 1);

    // (42 + 8) * 2 = 100
    internal_assert(std::get<int64_t>(res.lanes[0]) == 100)
        << "Variable scoping / Let evaluation failed.";
}

void test_edge_cases() {
    ExprInterpreter interp;

    // 1. Scalar condition broadcast onto vector values via select().
    Expr ramp = Ramp::make(Expr(10), Expr(1), 4);
    Expr bc = Broadcast::make(Expr(99), 4);
    Expr sel_t = select(const_true(), ramp, bc);
    Expr sel_f = select(const_false(), ramp, bc);
    internal_assert(interp.eval(sel_t) == interp.eval(ramp));
    internal_assert(interp.eval(sel_f) == interp.eval(bc));

    // 2. Div INT32_MIN / -1 sets did_overflow on no-overflow signed int32.
    Expr div_ovf = Div::make(Expr(std::numeric_limits<int32_t>::min()), Expr(-1));
    internal_assert(interp.eval(div_ovf).did_overflow);

    // 3. Out-of-range shift_right and shift_left set did_overflow cleanly.
    Expr shr_neg = Call::make(Int(32), Call::shift_right, {Expr(16), Expr(-1)}, Call::PureIntrinsic);
    Expr shr_big = Call::make(Int(32), Call::shift_right, {Expr(16), Expr(32)}, Call::PureIntrinsic);
    Expr shl_big = Call::make(UInt(8), Call::shift_left, {cast<uint8_t>(1), cast<uint8_t>(8)}, Call::PureIntrinsic);
    internal_assert(interp.eval(shr_neg).did_overflow);
    internal_assert(interp.eval(shr_big).did_overflow);
    internal_assert(interp.eval(shl_big).did_overflow);

    // 4. Short-circuiting if_then_else does not trigger overflow from untaken branch.
    Expr ite_safe = Call::make(Int(32), Call::if_then_else,
                               {const_true(), Expr(7), div_ovf},
                               Call::PureIntrinsic);
    auto ite_res = interp.eval(ite_safe);
    internal_assert(!ite_res.did_overflow && std::get<int64_t>(ite_res.lanes[0]) == 7);

    // 5. Narrow float rounding (Float(32) and BFloat(16)).
    Expr f32_sum = Add::make(Expr(1.0f), Expr(1e-8f));
    auto f32_res = interp.eval(f32_sum);
    internal_assert(std::get<double>(f32_res.lanes[0]) == static_cast<double>(1.0f + 1e-8f));

    Expr bf16_val = cast(BFloat(16), Expr(1.0001f));
    auto bf16_res = interp.eval(bf16_val);
    internal_assert(std::get<double>(bf16_res.lanes[0]) == static_cast<double>(bfloat16_t(1.0001f)));

    // 6. VectorReduce Int(64) overflow without host UB.
    Expr big64 = Broadcast::make(Expr(std::numeric_limits<int64_t>::max()), 2);
    Expr vr_ovf = VectorReduce::make(VectorReduce::Add, big64, 1);
    internal_assert(interp.eval(vr_ovf).did_overflow);

    // 7. Shuffle producing more lanes than its input vector (must not clobber result).
    Expr bcast_shuf = Shuffle::make_broadcast(Broadcast::make(const_true(), 2), 2);
    auto bcast_res = interp.eval(bcast_shuf);
    internal_assert(bcast_res.type == UInt(1, 4) && bcast_res.lanes.size() == 4);
    for (int i = 0; i < 4; i++) {
        internal_assert(std::get<uint64_t>(bcast_res.lanes[i]) == 1);
    }

    // 8. Call arg evaluation preserves did_overflow from earlier arguments.
    Expr ret_sec = Call::make(Int(32), Call::return_second, {div_ovf, Expr(5)}, Call::PureIntrinsic);
    auto ret_sec_res = interp.eval(ret_sec);
    internal_assert(ret_sec_res.did_overflow && std::get<int64_t>(ret_sec_res.lanes[0]) == 5);

    // 9. Float Mod follows Halide's floor-division definition (a - b * floor(a / b)),
    // including negative divisors and NaN on mod by 0.
    Expr fmod_neg = Mod::make(Expr(46.0), Expr(-4.25));
    auto fmod_neg_res = interp.eval(fmod_neg);
    internal_assert(std::get<double>(fmod_neg_res.lanes[0]) == -0.75);

    Expr fmod_zero = Mod::make(Expr(-11.5f), Expr(0.0f));
    auto fmod_zero_res = interp.eval(fmod_zero);
    internal_assert(std::isnan(std::get<double>(fmod_zero_res.lanes[0])));

    // 10. Min/Max match Halide's select(a < b, a, b) / select(a > b, a, b)
    // NaN semantics (always returning the second operand if either is NaN).
    Expr nan_f32 = FloatImm::make(Float(32), std::numeric_limits<double>::quiet_NaN());
    auto min_nan_lhs = interp.eval(Min::make(nan_f32, Expr(-10.75f)));
    internal_assert(std::get<double>(min_nan_lhs.lanes[0]) == -10.75);
    auto min_nan_rhs = interp.eval(Min::make(Expr(-10.75f), nan_f32));
    internal_assert(std::isnan(std::get<double>(min_nan_rhs.lanes[0])));

    Expr nan_bf16 = FloatImm::make(BFloat(16), std::numeric_limits<double>::quiet_NaN());
    auto max_nan_rhs = interp.eval(Max::make(FloatImm::make(BFloat(16), 7.0), nan_bf16));
    internal_assert(std::isnan(std::get<double>(max_nan_rhs.lanes[0])));
    auto max_nan_lhs = interp.eval(Max::make(nan_bf16, FloatImm::make(BFloat(16), 7.0)));
    internal_assert(std::get<double>(max_nan_lhs.lanes[0]) == 7.0);
}

int main() {
    test_scalar_equivalence();
    test_vector_operations();
    test_let_and_scoping();
    test_edge_cases();

    printf("Success!\n");
    return 0;
}
