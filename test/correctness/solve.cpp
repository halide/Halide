#include "Halide.h"

#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <string>

using namespace Halide;
using namespace Halide::Internal;

namespace {
Expr x = Variable::make(Int(32), "x");
Expr y = Variable::make(Int(32), "y");
Expr z = Variable::make(Int(32), "z");

Expr ux = Variable::make(UInt(32), "x");
Expr uy = Variable::make(UInt(32), "y");
Expr uz = Variable::make(UInt(32), "z");

// Assert that solve_expression produces exactly the given expected expression.
void check_solve(const Expr &in, const Expr &expected) {
    SolverResult solved = solve_expression(in, "x");
    if (!equal(solved.result, expected)) {
        std::cerr << "solve_expression produced unexpected result:\n"
                  << "  input:    " << in << "\n"
                  << "  expected: " << expected << "\n"
                  << "  actual:   " << solved.result << "\n";
        std::abort();
    }
}

void check_interval(const Expr &a, const Interval &i, bool outer) {
    Interval result =
        outer ? solve_for_outer_interval(a, "x") : solve_for_inner_interval(a, "x");
    result.min = simplify(result.min);
    result.max = simplify(result.max);
    if (!equal(result.min, i.min) || !equal(result.max, i.max)) {
        std::cerr << "Expression " << a << " solved to the interval:\n"
                  << "  min: " << result.min << "\n"
                  << "  max: " << result.max << "\n"
                  << " instead of:\n"
                  << "  min: " << i.min << "\n"
                  << "  max: " << i.max << "\n";
        std::abort();
    }
}

void check_outer_interval(const Expr &a, const Expr &min, const Expr &max) {
    check_interval(a, Interval(min, max), true);
}

void check_inner_interval(const Expr &a, const Expr &min, const Expr &max) {
    check_interval(a, Interval(min, max), false);
}

void check_and_condition(const Expr &orig, const Expr &result, const Interval &i) {
    Scope<Interval> s;
    s.push("x", i);
    Expr cond = and_condition_over_domain(orig, s);
    if (!equal(cond, result)) {
        std::cerr << "Expression " << orig
                  << " reduced to " << cond
                  << " instead of " << result << "\n";
        std::abort();
    }
}

// Assert that solve_expression produces a result that is semantically
// equivalent to the input under the given substitution. This is used for
// cases where we care about preserved meaning, not exact syntactic form.
void check_solve_equivalent(const Expr &in, const std::map<std::string, Expr> &vars) {
    SolverResult solved = solve_expression(in, "x");
    Expr in_v = simplify(substitute(vars, in));
    Expr out_v = simplify(substitute(vars, solved.result));
    if (!equal(in_v, out_v)) {
        std::cerr << "solve_expression changed value under substitution:\n"
                  << "  input:    " << in << "\n"
                  << "  solved:   " << solved.result << "\n";
        for (const auto &[name, val] : vars) {
            std::cerr << "  " << name << " = " << val << "\n";
        }
        std::cerr << "  input evaluated:  " << in_v << "\n"
                  << "  solved evaluated: " << out_v << "\n";
        std::abort();
    }
}

// The solver was rewriting `f(x) + b @ c` to `f(x) @ c - b` for every
// comparison @, but for unsigned types the subtraction wraps, which
// does not preserve the *ordering* comparisons LT/LE/GT/GE (the EQ/NE
// rewrite is still valid under modular arithmetic, so those stay).
void test_unsigned_ordering_not_rearranged() {
    // A concrete substitution that demonstrates the wrap: with x = 4 and
    // y = (uint32_t)-14 = 4294967282, x + y = 4294967286, so
    // `x + y < 1641646169` is false. The buggy rewrite `x < 1641646169 - y`
    // underflows 1641646169 - 4294967282 to 1641646183, making it true.
    std::map<std::string, Expr> vars{
        {"x", UIntImm::make(UInt(32), 4)},
        {"y", UIntImm::make(UInt(32), 4294967282u)},
    };

    Expr c = UIntImm::make(UInt(32), 1641646169u);
    check_solve_equivalent(ux + uy < c, vars);
    check_solve_equivalent(ux + uy <= c, vars);
    check_solve_equivalent(ux + uy > c, vars);
    check_solve_equivalent(ux + uy >= c, vars);

    // The symmetric subtraction form must be preserved too.
    check_solve_equivalent(ux - uy < c, vars);
    check_solve_equivalent(ux - uy <= c, vars);
    check_solve_equivalent(ux - uy > c, vars);
    check_solve_equivalent(ux - uy >= c, vars);
}

// EQ/NE rewrites are still safe under modular arithmetic (modular equivalence
// preserves equality), so these should continue to be rewritten to isolate x
// on the left.
void test_unsigned_equality_still_rearranged() {
    Expr c = UIntImm::make(UInt(32), 2u);

    // `x + y == c` should solve to `x == c - y`, matching existing tests
    // in src/Solve.cpp's solve_test() for unsigned rewrites.
    check_solve(ux + uy == c, ux == (c - uy));
    check_solve(ux + uy != c, ux != (c - uy));
}

// The solver was rewriting `f(x) * y @ b` to forms involving `b / y` and `b % y`
// even when `y` was a non-constant expression. When `y` evaluates to zero the
// rewrite changes the expression's value even though Halide defines
// div/mod-by-zero to return zero -- `a * 0 == b` becomes `a == b/0 && b%0 == 0`
// which collapses to `a == 0 && b == 0`, losing the original "always false when
// b != 0" semantics.
void test_nonconstant_multiplier_not_rewritten() {
    // At y = 0, `x * y == 1` is the well-defined `0 == 1 == false`.
    // The buggy rewrite `x == 1/y && 1%y == 0` evaluates to
    // `x == 0 && true == true`, which is true at x = 0 -- changing the
    // value of the expression.
    std::map<std::string, Expr> vars_zero{
        {"x", Expr(7)},
        {"y", Expr(0)},
    };
    check_solve_equivalent(x * y == 1, vars_zero);
    check_solve_equivalent(x * y != 1, vars_zero);

    // Non-zero y: must still be semantically preserved.
    std::map<std::string, Expr> vars_nonzero{
        {"x", Expr(7)},
        {"y", Expr(3)},
    };
    check_solve_equivalent(x * y == 1, vars_nonzero);
    check_solve_equivalent(x * y != 1, vars_nonzero);
}

// The guarded form of the Mul rewrite -- a positive constant multiplier --
// must continue to work after the fix. visit(Div) constant-folds when both
// operands are const, so `Div::make(7, 3)` reduces to 2 during mutation;
// there is no analogous fold for Mod so the Mod node stays.
void test_positive_const_multiplier_still_rewritten() {
    Expr seven = Expr(7);
    Expr three = Expr(3);
    check_solve(3 * x == 7,
                (x == 2) && (Mod::make(seven, three) == 0));
    check_solve(3 * x != 7,
                (x != 2) || (Mod::make(seven, three) != 0));
}

// IROperator::is_const(e, -1) used to ignore signedness in casts. When `c`
// was a cast from `-1` to uint8, Solve.cpp's `f(x) * c cmp b` rewrite for
// `c == -1` treated `c` as -1 rather than the correct value (255).
void test_cast_signedness_respected() {
    // int32(uint8(-1_i8)) == 255, not -1.
    Expr fake_negative_one = Cast::make(Int(32), Cast::make(UInt(8), -1));

    // Let N = fake_negative_one.
    // Broken: y < N * x ~> x < -y    ~> 1 < -100      ~> false
    // Fixed:  y < N * x ~> x * N > y ~> 1 * 255 > 100 ~> true
    std::map<std::string, Expr> vars{
        {"x", Expr(1)},
        {"y", Expr(100)},
    };
    check_solve_equivalent(y < fake_negative_one * x, vars);
    check_solve_equivalent(y <= fake_negative_one * x, vars);
    check_solve_equivalent(y > fake_negative_one * x, vars);
    check_solve_equivalent(y >= fake_negative_one * x, vars);
    check_solve_equivalent(y == fake_negative_one * x, vars);
    check_solve_equivalent(y != fake_negative_one * x, vars);
}

// Solver used to rewrite `f(x) + f(x) -> f(x) * 2` via `operator*(Expr, int)`,
// which rejects constants that don't fit in the expression type. For UInt(1),
// the literal 2 isn't representable, aborting the whole solve. Use Mul::make
// directly with make_const (which truncates modulo width) so the rewrite
// applies soundly for every integer type -- for UInt(1), `a * 2` correctly
// becomes `a * 0`, matching the modular value of `a + a`.
void test_solve_does_not_abort_on_narrow_self_add() {
    Expr bx = Variable::make(UInt(1), "x");
    // This used to abort with
    //   "Integer constant 2 will be implicitly coerced to type uint1..."
    SolverResult s = solve_expression(bx + bx, "x");
    // The actual rewritten form is unimportant here -- the test just locks
    // in that solve_expression doesn't abort on this shape.
    if (!s.result.defined()) {
        std::cerr << "solve_expression returned undefined on `x + x` (UInt(1))\n";
        std::abort();
    }
}

// Solver's `f(x)/a + g(x) -> (f(x) + g(x) * a) / a` rewrite is only valid
// under non-wrapping arithmetic: modularly, g(x)*a can overflow the width
// and the rewrite changes the computed value. Guard it on no_overflow_int.
void test_narrow_div_add_equivalence() {
    // Reproduced from the fuzzer (seed 9414558261169807111, minimized):
    // `(uint8(a4)/137) + uint8(a4)` at a4=-13 (uint8 243) is
    //   243/137 + 243 = 1 + 243 = 244 (uint8, no wrap).
    // The previous rewrite would convert this to
    //   (uint8(a4) * 138) / 137
    // which at uint8 243 gives (243*138 mod 256)/137 = 254/137 = 1.
    Expr a = Variable::make(Int(32), "a");
    Expr u = Cast::make(UInt(8), a);
    Expr input = u / UIntImm::make(UInt(8), 137) + u;
    SolverResult s = solve_expression(input, "a");
    // Verify by concrete substitution: the solved expression must evaluate
    // to the same value as the input at a = -13.
    std::map<std::string, Expr> subst{{"a", Expr(-13)}};
    Expr in_v = simplify(substitute(subst, input));
    Expr out_v = simplify(substitute(subst, s.result));
    if (!equal(in_v, out_v)) {
        std::cerr << "solve_expression changed value on narrow div+add:\n"
                  << "  input:  " << input << " -> " << in_v << "\n"
                  << "  solved: " << s.result << " -> " << out_v << "\n";
        std::abort();
    }
}

// Simplify_Cast was applying a cast-chain simplification
//   int32(uint64(X)) -> int32(X)
// whenever widths and the two outer types all lined up for the
// "sign-extend then truncate" shape. The rule's correctness depends on
// the *inner* cast actually being a sign/zero extend, which only holds
// when its source is an integer. For `int32(uint64(float64(a)))` the
// inner cast is an fp-to-uint conversion, which has entirely different
// semantics -- so the stripped form `int32(float64(a))` evaluates to a
// different value (fp-to-int vs fp-to-uint-then-truncate).
void test_simplify_preserves_float_to_uint_cast_chain() {
    Expr a = Variable::make(Int(32), "a");
    Expr chained = Cast::make(Int(32),
                              Cast::make(UInt(64),
                                         Cast::make(Float(64), a)));
    Expr simplified = simplify(chained);

    // At a = -21, the two forms must agree.
    std::map<std::string, Expr> subst{{"a", Expr(-21)}};
    Expr v1 = simplify(substitute(subst, chained));
    Expr v2 = simplify(substitute(subst, simplified));
    if (!equal(v1, v2)) {
        std::cerr << "simplify changed the value of a cast chain:\n"
                  << "  original:   " << chained << " -> " << v1 << "\n"
                  << "  simplified: " << simplified << " -> " << v2 << "\n";
        std::abort();
    }
}

void test_simple_cases() {
    // Check some simple cases
    check_solve(3 - 4 * x, x * (-4) + 3);
    check_solve(min(5, x), min(x, 5));
    check_solve(max(5, (5 + x) * y), max(x * y + 5 * y, 5));
    check_solve(5 * y + 3 * x == 2, ((x == ((2 - (5 * y)) / 3)) && (((2 - (5 * y)) % 3) == 0)));
    check_solve(min(min(z, x), min(x, y)), min(x, min(y, z)));
    check_solve(min(x + y, x + 5), x + min(y, 5));
}

void test_simple_division_cases() {
    // Check solver with expressions containing division
    check_solve(x + (x * 2) / 2, x * 2);
    check_solve(x + (x * 2 + y) / 2, x * 2 + (y / 2));
    // Note: x + (x*2 - y)/2 == (x*4 - y)/2 for all integers (floor division);
    // the split form x*2 - y/2 is incorrect when y is odd.
    check_solve(x + (x * 2 - y) / 2, (x * 4 - y) / 2);
    check_solve(x + (-(x * 2) / 2), x * 0);
    check_solve(x + (-(x * 2 + -3)) / 2, x * 0 + 1);
    check_solve(x + (z - (x * 2 + -3)) / 2, x * 0 + (z - (-3)) / 2);
    check_solve(x + (y * 16 + (z - (x * 2 + -1))) / 2,
                (x * 0) + (((z - -1) + (y * 16)) / 2));

    check_solve((x * 9 + 3) / 4 - x * 2, (x * 1 + 3) / 4);
    check_solve((x * 9 + 3) / 4 + x * 2, (x * 17 + 3) / 4);
    check_solve(x * 2 + (x * 9 + 3) / 4, (x * 17 + 3) / 4);
}

void test_integer_overflow() {
    using ConciseCasts::i16;
    // Check the solver doesn't perform transformations that change integer overflow behavior.
    check_solve(i16(x + y) * i16(2) / i16(2), i16(x + y) * i16(2) / i16(2));
}

void test_let_statements() {
    // A let statement
    check_solve(Let::make("z", 3 + 5 * x, y + z < 8),
                x <= (((8 - (3 + y)) - 1) / 5));

    // A let statement where the variable gets used twice.
    check_solve(Let::make("z", 3 + 5 * x, y + (z + z) < 8),
                x <= (((8 - (6 + y)) - 1) / 10));

    // Something where we expect a let in the output.
    Expr e = y + 1;
    for (int i = 0; i < 10; i++) {
        e *= (e + 1);
    }
    SolverResult solved = solve_expression(x + e < e * e, "x");
    if (!(solved.fully_solved && solved.result.as<Let>())) {
        std::cerr << "Expected fully-solved Let-bearing result\n";
        std::abort();
    }
}

void test_integer_rounding_brute_force() {
    // Solving inequalities for integers is a pain to get right with
    // all the rounding rules. Check we didn't make a mistake with
    // brute force.
    for (int den = -3; den <= 3; den++) {
        if (den == 0) {
            continue;
        }
        for (int num = 5; num <= 10; num++) {
            Expr in[] = {
                {x * den < num},
                {x * den <= num},
                {x * den == num},
                {x * den != num},
                {x * den >= num},
                {x * den > num},
                {x / den < num},
                {x / den <= num},
                {x / den == num},
                {x / den != num},
                {x / den >= num},
                {x / den > num},
            };
            for (const auto &e : in) {
                SolverResult solved = solve_expression(e, "x");
                if (!solved.fully_solved) {
                    std::cerr << "Error: failed to solve for x in " << e << "\n";
                    std::abort();
                }
                Expr out = simplify(solved.result);
                for (int i = -10; i < 10; i++) {
                    Expr in_val = substitute("x", i, e);
                    Expr out_val = substitute("x", i, out);
                    in_val = simplify(in_val);
                    out_val = simplify(out_val);
                    if (!equal(in_val, out_val)) {
                        std::cerr << "Error: "
                                  << e << " is not equivalent to "
                                  << out << " when x == " << i << "\n";
                        std::abort();
                    }
                }
            }
        }
    }
}

void test_regression_combinatorial_explosion() {
    // Check for combinatorial explosion
    Expr e = x + y;
    for (int i = 0; i < 20; i++) {
        e += (e + 1) * y;
    }
    SolverResult solved = solve_expression(e, "x");
    if (!(solved.fully_solved && solved.result.defined())) {
        std::cerr << "Expected fully-solved defined result for combinatorial case\n";
        std::abort();
    }
}

void test_unsolvable_cases_are_unsolvable() {
    // Check some things that we don't expect to work.

    // Quadratics:
    if (solve_expression(x * x < 4, "x").fully_solved) {
        std::cerr << "Expected quadratic to not be fully solved\n";
        std::abort();
    }

    // Function calls, cast nodes, or multiplications by unknown sign
    // don't get inverted, but the bit containing x still gets moved
    // leftwards.
    check_solve(4.0f > sqrt(x), sqrt(x) < 4.0f);

    check_solve(4 > y * x, x * y < 4);
}

void test_interval_solutions() {
    // Now test solving for an interval
    check_inner_interval(x > 0, 1, Interval::pos_inf());
    check_inner_interval(x < 100, Interval::neg_inf(), 99);
    check_outer_interval(x > 0 && x < 100, 1, 99);
    check_inner_interval(x > 0 && x < 100, 1, 99);

    Expr c = Variable::make(Bool(), "c");
    check_outer_interval(Let::make("y", 0, x > y && x < 100), 1, 99);
    check_outer_interval(Let::make("c", x > 0, c && x < 100), 1, 99);

    check_outer_interval((x >= 10 && x <= 90) && sin(x) > 0.5f, 10, 90);
    check_inner_interval((x >= 10 && x <= 90) && sin(x) > 0.6f, Interval::pos_inf(), Interval::neg_inf());

    check_inner_interval(x == 10, 10, 10);
    check_outer_interval(x == 10, 10, 10);

    check_inner_interval(!(x != 10), 10, 10);
    check_outer_interval(!(x != 10), 10, 10);

    check_inner_interval(3 * x + 4 < 27, Interval::neg_inf(), 7);
    check_outer_interval(3 * x + 4 < 27, Interval::neg_inf(), 7);

    check_inner_interval(min(x, y) > 17, 18, y);
    check_outer_interval(min(x, y) > 17, 18, Interval::pos_inf());

    check_inner_interval(x / 5 < 17, Interval::neg_inf(), 84);
    check_outer_interval(x / 5 < 17, Interval::neg_inf(), 84);

    // min/max of booleans are logical And/Or (and_condition_over_domain and the
    // simplifier produce these). Solving must treat them as such so that Not
    // distributes (De Morgan). Regression: !min(...) was solved like !a && !b
    // instead of !a || !b.
    // min(x<0, x<2) == (x<0), so !min(...) == (x>=0):
    check_inner_interval(!min(x < 0, x < 2), 0, Interval::pos_inf());
    check_outer_interval(!min(x < 0, x < 2), 0, Interval::pos_inf());
    // max(x<0, x<2) == (x<2), so !max(...) == (x>=2):
    check_inner_interval(!max(x < 0, x < 2), 2, Interval::pos_inf());
    check_outer_interval(!max(x < 0, x < 2), 2, Interval::pos_inf());
    // Non-negated forms: min(x<5,x<9) == (x<5); max(x<5,x<9) == (x<9):
    check_outer_interval(min(x < 5, x < 9), Interval::neg_inf(), 4);
    check_outer_interval(max(x < 5, x < 9), Interval::neg_inf(), 8);
}

void test_and_condition_over_domain() {
    // Test anding a condition over a domain
    check_and_condition(x > 0, const_true(), Interval(1, y));
    check_and_condition(x > 0, const_true(), Interval(5, y));
    check_and_condition(x > 0, const_false(), Interval(-5, y));
    check_and_condition(x > 0 && x < 10, const_true(), Interval(1, 9));
    check_and_condition(x > 0 || sin(x) == 0.5f, const_true(), Interval(100, 200));

    check_and_condition(x <= 0, const_true(), Interval(-100, 0));
    check_and_condition(x <= 0, const_false(), Interval(-100, 1));

    check_and_condition(x <= 0 || y > 2, const_true(), Interval(-100, 0));
    check_and_condition(x > 0 || y > 2, 2 < y, Interval(-100, 0));

    check_and_condition(x == 0, const_true(), Interval(0, 0));
    check_and_condition(x == 0, const_false(), Interval(-10, 10));
    check_and_condition(x != 0, const_false(), Interval(-10, 10));
    check_and_condition(x != 0, const_true(), Interval(-20, -10));

    check_and_condition(y == 0, y == 0, Interval(-10, 10));
    check_and_condition(y != 0, y != 0, Interval(-10, 10));
    check_and_condition((x == 5) && (y != 0), const_false(), Interval(-10, 10));
    check_and_condition((x == 5) && (y != 3), y != 3, Interval(5, 5));
    check_and_condition((x != 0) && (y != 0), const_false(), Interval(-10, 10));
    check_and_condition((x != 0) && (y != 0), y != 0, Interval(-20, -10));
}

void test_regression_signed_integer_overflow_pow() {
    // This case used to break due to signed integer overflow in
    // the simplifier.
    Expr a16 = Load::make(Int(16), "a", {x});
    Expr b16 = Load::make(Int(16), "b", {x});
    Expr lhs = pow(cast<int32_t>(a16), 2) + pow(cast<int32_t>(b16), 2);

    Scope<Interval> s;
    s.push("x", Interval(-10, 10));
    Expr cond = and_condition_over_domain(lhs < 0, s);
    if (is_const_one(simplify(cond))) {
        std::cerr << "Expected cond to not simplify to const_one\n";
        std::abort();
    }
}

void test_regression_infinite_recursion_min_max() {
    // This cause use to cause infinite recursion:
    Expr t = Variable::make(Int(32), "t");
    Expr test = (x <= min(max((y - min(((z * x) + t), t)), 1), 0));
    Interval result = solve_for_outer_interval(test, "z");
}

void test_regression_exponential_behavior_min_max() {
    // This case caused exponential behavior
    Expr t = Variable::make(Int(32), "t");
    for (int i = 0; i < 50; i++) {
        t = min(t, Variable::make(Int(32), unique_name('v')));
        t = max(t, Variable::make(Int(32), unique_name('v')));
    }
    solve_for_outer_interval(t <= 5, "t");
    solve_for_inner_interval(t <= 5, "t");
}

void test_partial_solves() {
    // Check for partial results
    check_solve(max(min(y, x), x), max(min(x, y), x));
    check_solve(min(y, x) + max(y, 2 * x), min(x, y) + max(x * 2, y));
    check_solve((min(x, y) + min(y, x)) * max(y, x), (min(x, y) * 2) * max(x, y));
    check_solve(max((min((y * x), x) + min((1 + y), x)), (y + 2 * x)),
                max((min((x * y), x) + min(x, (1 + y))), (x * 2 + y)));
}

void test_regression_infinite_recursion_add_sub() {
    check_solve(5 - (4 - 4 * ux), ux * (4) + 1);
    check_solve(uz - (uy - ux), ux + (uz - uy));
    check_solve(uz - (uy - ux) == 2, ux == 2 - (uz - uy));

    check_solve(ux - (ux - uy), (ux - ux) + uy);

    // This is used to cause infinite recursion
    Expr expr = Add::make(uz, Sub::make(ux, uy));
    SolverResult solved = solve_expression(expr, "y");
}

void test_regression_multiply_distribution() {
    // This case was incorrect due to canonicalization of the multiply
    // occurring after unpacking the LHS.
    check_solve((y - z) * x, x * (y - z));
}

void test_regression_skipped_mix_max() {
    // These cases were incorrectly not flipping min/max when moving
    // it out of the RHS of a subtract.
    check_solve(min(x - y, x - z), x - max(y, z));
    check_solve(min(x - y, x), x - max(y, 0));
    check_solve(min(x, x - y), x - max(y, 0));
    check_solve(max(x - y, x - z), x - min(y, z));
    check_solve(max(x - y, x), x - min(y, 0));
    check_solve(max(x, x - y), x - min(y, 0));
}

void test_mixed_add_sub() {
    // Check mixed add/sub
    check_solve(min(x - y, x + z), x + min(0 - y, z));
    check_solve(max(x - y, x + z), x + max(0 - y, z));
    check_solve(min(x + y, x - z), x + min(y, 0 - z));
    check_solve(max(x + y, x - z), x + max(y, 0 - z));
}

void test_broadcast() {
    check_solve((5 * Broadcast::make(x, 4) + y) / 5,
                Broadcast::make(x, 4) + (Broadcast::make(y, 4) / 5));
}

void test_select() {
    // Select negates the condition to move x leftward
    check_solve(select(y < z, z, x),
                select(y >= z, x, z));

    // Select negates the condition and then mutates it, moving x
    // leftward (despite the simplifier preferring < to >).
    check_solve(select(x < 10, 10, x),
                select(x >= 10, x, 10));
}

// Dividing both sides of f(x)*b == c by b is unsound for floats when b could
// be zero: x*0 == 0 is always true, but x == 0/0 (NaN) is always false.
void test_float_mul_eq_zero_divisor_not_rewritten() {
    Expr xf = Variable::make(Float(32), "x");
    Expr yf = Variable::make(Float(32), "y");
    // With y=0, x=5: yf * xf == 0 is true; the buggy rewrite produced
    // xf == 0/0 (NaN), which is always false regardless of x.
    check_solve_equivalent(make_const(Float(32), 0.0f) == (yf * xf),
                           {{"x", make_const(Float(32), 5.0f)},
                            {"y", make_const(Float(32), 0.0f)}});
    // NE variant: y*x != 0 with y=0, x=5 is false; buggy rewrite made it true.
    check_solve_equivalent(make_const(Float(32), 0.0f) != (yf * xf),
                           {{"x", make_const(Float(32), 5.0f)},
                            {"y", make_const(Float(32), 0.0f)}});
}

// The solver must NOT call the full Halide simplifier when negating a select
// condition to swap true/false branches.  The simplifier can aggressively
// rewrite float conditions (e.g. x + y == x → y == 0, or a - a%C == b → a == b)
// in ways that diverge from concrete evaluation.  The solver only needs to flip
// the outermost operator; shallow_negate_cond does exactly that.
void test_float_select_condition_not_simplified() {
    Expr xf = Variable::make(Float(32), "x");
    Expr yf = Variable::make(Float(32), "y");
    Expr zf = Variable::make(Float(32), "z");

    // select(cond, const, f(x)) → select(!cond, f(x), const)
    // cond = (y + z/C) == y: simplify(!cond) would drop z/C and give y != y = false,
    // but the correct negation is (y + z/C) != y.
    check_solve_equivalent(
        select(yf + zf / make_const(Float(32), 1e9f) == yf,
               make_const(Float(32), 42.0f), xf),
        {{"x", make_const(Float(32), 7.0f)},
         {"y", make_const(Float(32), 1e30f)},  // y+z/C rounds to y
         {"z", make_const(Float(32), 1.0f)}});

    // cond = (a - a%C) != b: simplify(!cond) would drop %C and give a == b
    check_solve_equivalent(
        select((yf - Halide::Internal::Mod::make(yf, make_const(Float(32), -8.0e8f))) != zf,
               make_const(Float(32), 0.0f), xf),
        {{"x", make_const(Float(32), 3.0f)},
         {"y", make_const(Float(32), 1.0f)},
         {"z", make_const(Float(32), 1.5e9f)}});
}

void test_outer_interval_max_min() {
    // max(x, 1) * 2 <= x is always false: the max branch gives 2*x <= x (so
    // x <= 0) while the constant branch gives 2 <= x (so x >= 2); these
    // constraints are disjoint, so the outer interval is empty.
    check_outer_interval(max(x, 1) * 2 <= x, Interval::pos_inf(), Interval::neg_inf());

    // max(abs(select(x < 0, f(x-1), 5)), 2) <= x: the constant branch requires
    // 2 <= x (i.e. x >= 2), so x < 2 is always false regardless of f.
    // abs(Int(32)) returns UInt(32) in Halide, so cast back to Int(32) first to
    // keep max(...) as the outermost node (otherwise an implicit Cast wraps it).
    Expr fx1 = Call::make(Int(32), "f", {x - 1}, Call::PureExtern);
    Expr abs_val = cast<int32_t>(Halide::abs(select(x < 0, fx1, Expr(5))));
    Expr expr2 = max(abs_val, 2) <= x;
    check_outer_interval(expr2, 2, Interval::pos_inf());
}

void test_solve_far_side_min_max() {
    // Handle min/max on the far side of a comparison, as emitted by
    // extent-clamped vector guards. Some decomposed terms no longer contain x.

    // c <= min(a, b)  <=>  c <= a && c <= b
    check_inner_interval(x * 8 + 7 <= min((x + 1) * 8, 100), Interval::neg_inf(), 11);
    check_outer_interval(x * 8 + 7 <= min((x + 1) * 8, 100), Interval::neg_inf(), 11);

    // c <= max(a, b)  <=>  c <= a || c <= b
    check_inner_interval(x * 8 + 7 <= max((x - 1) * 8, 100), Interval::neg_inf(), 11);
    check_outer_interval(x * 8 + 7 <= max((x - 1) * 8, 100), Interval::neg_inf(), 11);

    // c >= min(a, b)  <=>  c >= a || c >= b
    check_inner_interval(x * 8 >= min((x + 1) * 8, 100), 13, Interval::pos_inf());
    check_outer_interval(x * 8 >= min((x + 1) * 8, 100), 13, Interval::pos_inf());

    // c >= max(a, b)  <=>  c >= a && c >= b
    check_inner_interval(x * 8 >= max((x - 1) * 8, 100), 13, Interval::pos_inf());
    check_outer_interval(x * 8 >= max((x - 1) * 8, 100), 13, Interval::pos_inf());

    // The same guard through a let binding.
    Expr bound = Variable::make(Int(32), "b");
    check_inner_interval(Let::make("b", min((x + 1) * 8, 100), x * 8 + 7 <= bound),
                         Interval::neg_inf(), 11);
    check_outer_interval(Let::make("b", min((x + 1) * 8, 100), x * 8 + 7 <= bound),
                         Interval::neg_inf(), 11);
}

void test_solve_no_var_polarity() {
    // A condition that doesn't mention the variable being solved for still has
    // to respect the polarity we're solving for. Under a negation we want the
    // region where the condition is false, so a provably-true subcondition
    // contributes nothing rather than everything.
    //
    // All of these are tautologies, since a remainder mod 2 is always 0 or 1,
    // so every value of x satisfies them.
    Expr y = Variable::make(Int(32), "y");

    // Only the outer interval is checked. An inner interval may always be
    // conservatively empty, but an outer one that's empty claims the condition
    // is nowhere true, which here would be wrong.
    check_outer_interval(((y % 2) == 0) || ((y % 2) == 1),
                         Interval::neg_inf(), Interval::pos_inf());

    // The De Morgan dual of the above. The Not flips the polarity, and the
    // comparisons underneath it are provable, so this used to come back as an
    // empty interval.
    check_outer_interval(!(((y % 2) != 1) && ((y % 2) != 0)),
                         Interval::neg_inf(), Interval::pos_inf());
}

void test_solve_interval_bool_wrapping_and_float() {
    // Regression tests for SolveForInterval on non-no_overflow_int types:
    //   1. LT/GT used to rewrite a < b -> a <= b - 1 and a > b -> a >= b + 1
    //      unconditionally, which wrapped for uint1/uintN/int8/int16 and
    //      corrupted floats.
    //   2. Boolean EQ/NE had `&&` instead of `||` between their two clauses,
    //      causing !(a == b) and !(a != b) to solve to everything.
    //   3. Unhandled uint1 arithmetic nodes (Add/Sub/Mul/...) fell through to
    //      IRVisitor and returned their last child's interval.
    Expr by = Cast::make(UInt(1), y);
    Expr bz = Cast::make(UInt(1), z);
    Expr bx = Cast::make(UInt(1), x);
    Expr b_false = UIntImm::make(UInt(1), 0);
    Expr b_true = UIntImm::make(UInt(1), 1);

    // false < by depends on y (not x), so inner interval must be empty (not
    // everything, which false <= (by - true) previously proved).
    check_inner_interval(b_false < by, Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(b_false < by, Interval::neg_inf(), Interval::pos_inf());
    check_inner_interval(by > b_false, Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(by > b_false, Interval::neg_inf(), Interval::pos_inf());
    check_inner_interval(b_true > by, Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(b_true > by, Interval::neg_inf(), Interval::pos_inf());

    // Variable-dependent boolean comparisons solve exactly via boolean algebra.
    // (x < 5) < (x < 10)  <=>  !(x < 5) && (x < 10)  <=>  5 <= x <= 9
    check_inner_interval((x < 5) < (x < 10), 5, 9);
    check_outer_interval((x < 5) < (x < 10), 5, 9);
    // (x < 10) > (x < 5)  <=>  (x < 10) && !(x < 5)  <=>  5 <= x <= 9
    check_inner_interval((x < 10) > (x < 5), 5, 9);
    check_outer_interval((x < 10) > (x < 5), 5, 9);
    // !((x < 5) == (x < 10))  <=>  5 <= x <= 9
    check_inner_interval(!((x < 5) == (x < 10)), 5, 9);
    check_outer_interval(!((x < 5) == (x < 10)), 5, 9);
    // (x < 5) != (x < 10)  <=>  5 <= x <= 9 (outer is tight; inner may conservatively drop one disjunct)
    check_outer_interval((x < 5) != (x < 10), 5, 9);
    // !((x < 5) != (x < 10)) is true for x < 5 or x >= 10 (not everywhere)
    check_outer_interval(!((x < 5) != (x < 10)), Interval::neg_inf(), Interval::pos_inf());
    // Negated invariant boolean EQ/NE must NOT prove everything.
    check_inner_interval(!(by == bz), Interval::pos_inf(), Interval::neg_inf());
    check_inner_interval(!(by != bz), Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(by == bz, Interval::neg_inf(), Interval::pos_inf());
    check_outer_interval(by != bz, Interval::neg_inf(), Interval::pos_inf());

    // Wrapping unsigned and narrow signed comparisons must not wrap b - 1 / b + 1.
    Expr u8_0 = UIntImm::make(UInt(8), 0);
    Expr u8_255 = UIntImm::make(UInt(8), 255);
    Expr u8_y = Cast::make(UInt(8), y);
    Expr u8_x = Cast::make(UInt(8), x);
    check_inner_interval(u8_0 < u8_y, Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(u8_0 < u8_y, Interval::neg_inf(), Interval::pos_inf());
    check_inner_interval(u8_y > u8_255, Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(u8_y > u8_255, Interval::pos_inf(), Interval::neg_inf());
    check_inner_interval(u8_x < UIntImm::make(UInt(8), 10), Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(u8_x < UIntImm::make(UInt(8), 10), Interval::neg_inf(), Interval::pos_inf());

    Expr i8_min = IntImm::make(Int(8), -128);
    Expr i8_max = IntImm::make(Int(8), 127);
    Expr i8_y = Cast::make(Int(8), y);
    check_inner_interval(i8_y < i8_min, Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(i8_y < i8_min, Interval::pos_inf(), Interval::neg_inf());
    check_inner_interval(i8_y > i8_max, Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(i8_y > i8_max, Interval::pos_inf(), Interval::neg_inf());

    // Float comparisons must not rewrite a < b to a <= b - 1.
    Expr f0 = FloatImm::make(Float(32), 0.0);
    Expr f_half = FloatImm::make(Float(32), 0.5);
    check_inner_interval(f0 < f_half, Interval::neg_inf(), Interval::pos_inf());
    check_outer_interval(f0 < f_half, Interval::neg_inf(), Interval::pos_inf());
    check_inner_interval(f_half > f0, Interval::neg_inf(), Interval::pos_inf());
    check_outer_interval(f_half > f0, Interval::neg_inf(), Interval::pos_inf());

    // Int(32) boundary constants must not overflow b - 1 / b + 1.
    Expr i32_min = IntImm::make(Int(32), std::numeric_limits<int32_t>::min());
    Expr i32_max = IntImm::make(Int(32), std::numeric_limits<int32_t>::max());
    check_inner_interval(x < i32_min, Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(x < i32_min, Interval::pos_inf(), Interval::neg_inf());
    check_inner_interval(x > i32_max, Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(x > i32_max, Interval::pos_inf(), Interval::neg_inf());
    check_inner_interval(!(x <= i32_max), Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(!(x <= i32_max), Interval::pos_inf(), Interval::neg_inf());
    check_inner_interval(!(x >= i32_min), Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(!(x >= i32_min), Interval::pos_inf(), Interval::neg_inf());

    // Unhandled uint1 arithmetic must fail conservatively rather than falling
    // through IRVisitor and picking up the RHS child's interval (`true`).
    check_inner_interval(Add::make(bx, b_true), Interval::pos_inf(), Interval::neg_inf());
    check_outer_interval(Add::make(bx, b_true), Interval::neg_inf(), Interval::pos_inf());
    check_inner_interval(Sub::make(bx, b_true), Interval::pos_inf(), Interval::neg_inf());
    check_inner_interval(Mul::make(bx, b_true), Interval::pos_inf(), Interval::neg_inf());
}

}  // namespace

int main(int argc, char **argv) {
    test_simple_cases();
    test_simple_division_cases();
    test_integer_overflow();
    test_let_statements();
    test_integer_rounding_brute_force();
    test_regression_combinatorial_explosion();
    test_unsolvable_cases_are_unsolvable();
    test_interval_solutions();
    test_and_condition_over_domain();
    test_regression_signed_integer_overflow_pow();
    test_regression_infinite_recursion_min_max();
    test_regression_exponential_behavior_min_max();
    test_partial_solves();
    test_regression_infinite_recursion_add_sub();
    test_regression_multiply_distribution();
    test_regression_skipped_mix_max();
    test_mixed_add_sub();
    test_broadcast();
    test_select();
    test_unsigned_ordering_not_rearranged();
    test_unsigned_equality_still_rearranged();
    test_nonconstant_multiplier_not_rewritten();
    test_positive_const_multiplier_still_rewritten();
    test_cast_signedness_respected();
    test_solve_does_not_abort_on_narrow_self_add();
    test_narrow_div_add_equivalence();
    test_simplify_preserves_float_to_uint_cast_chain();
    test_float_mul_eq_zero_divisor_not_rewritten();
    test_float_select_condition_not_simplified();
    test_outer_interval_max_min();
    test_solve_far_side_min_max();
    test_solve_no_var_polarity();
    test_solve_interval_bool_wrapping_and_float();
    std::printf("Success!\n");
    return 0;
}
