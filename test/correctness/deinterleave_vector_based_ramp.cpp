#include "Halide.h"
#include <iostream>
#include <stdio.h>

using namespace Halide;
using namespace Halide::Internal;

class CountShuffles : public IRVisitor {
    using IRVisitor::visit;
    void visit(const Shuffle *op) override {
        count++;
        IRVisitor::visit(op);
    }

public:
    int count = 0;
};

int main(int argc, char **argv) {
    // A dot product of 16 elements into 4 lanes (Arm's sdot shape), where one
    // factor is uniform over each group of 8 elements: k / 8 vectorizes as
    // ramp(x4(0), x4(1), 4) / x16(2). Splitting the store by 2 doesn't make
    // that ramp's lanes contiguous, and the halves of the reduction no longer
    // match a dot-product instruction, so rewrite_interleavings must not
    // deinterleave for a div or mod of a ramp with a vector base.
    Expr x = Variable::make(Int(32), "x");
    Expr v = Variable::make(Int(32).with_lanes(16), "v");
    Expr k = Ramp::make(Broadcast::make(0, 4), Broadcast::make(1, 4), 4);

    for (bool is_div : {true, false}) {
        Expr g = is_div ? k / Broadcast::make(2, 16) : k % Broadcast::make(2, 16);
        Expr dot = VectorReduce::make(VectorReduce::Add, v * g, 4);
        Stmt s = Store::make("out", dot, Ramp::make(x, 1, 4));
        s = rewrite_interleavings(s);

        CountShuffles shuffles;
        s.accept(&shuffles);
        if (shuffles.count != 0) {
            std::cout << "The " << (is_div ? "div" : "mod")
                      << " of a ramp with a vector base was deinterleaved:\n"
                      << s << "\n";
            return 1;
        }
    }

    // Shared DAG subexpression visited under two different lane-extraction
    // parameters (e.g. lane-width 1 inside a vector-based ramp stride and
    // lane-width 2 directly in the outer expression) must not collide in
    // Deinterleaver's memoization cache.
    {
        Expr cond = Broadcast::make(const_false(), 4);
        Expr shared_sel = Select::make(cond, Broadcast::make(make_const(UInt(16), 55963), 4),
                                       Broadcast::make(make_const(UInt(16), 2), 4));
        Expr stride_slice = Shuffle::make_slice(shared_sel, 1, 2, 2);
        Expr r = Ramp::make(Broadcast::make(make_const(UInt(16), 42786), 2), stride_slice, 2);
        Expr e = saturating_sub(r, shared_sel);
        Expr odd = extract_odd_lanes(e);
        if (odd.type() != UInt(16, 2)) {
            std::cout << "Unexpected type from extract_odd_lanes: " << odd.type() << "\n";
            return 1;
        }
        // Also verify lowering the resulting intrinsic does not hit a type mismatch.
        Expr lowered = lower_intrinsics(odd);
        if (lowered.type() != UInt(16, 2)) {
            std::cout << "Unexpected type after lower_intrinsics: " << lowered.type() << "\n";
            return 1;
        }
    }

    // Single-lane extraction through a slice of an interleave must update
    // lane_stride before recursing into the inner shuffle.
    {
        Expr a = Ramp::make(0, 1, 2);
        Expr b = Ramp::make(10, 1, 2);
        Expr inter = Shuffle::make_interleave({a, b});
        Expr sliced = Shuffle::make_slice(inter, 1, 2, 2);
        Expr lane1 = simplify(extract_lane(sliced, 1));
        if (!equal(lane1, Expr(11))) {
            std::cout << "extract_lane(slice(interleave(...)), 1) = " << lane1
                      << ", expected 11\n";
            return 1;
        }
    }

    // UInt(1) ramps with lane counts >= 2 must not fail implicit int coercion
    // or mis-evaluate lane indices in Deinterleave / FlattenNestedRamps.
    {
        Expr bool_ramp = Ramp::make(const_false(), const_true(), 4);
        Expr lane2 = simplify(extract_lane(bool_ramp, 2));
        if (!is_const_zero(lane2)) {
            std::cout << "extract_lane(ramp(false, true, 4), 2) = " << lane2
                      << ", expected false\n";
            return 1;
        }
        Expr even = simplify(extract_even_lanes(bool_ramp));
        if (!equal(even, Broadcast::make(const_false(), 2))) {
            std::cout << "extract_even_lanes(ramp(false, true, 4)) = " << even
                      << ", expected x2(false)\n";
            return 1;
        }
        Expr nested_bool = Ramp::make(Ramp::make(const_false(), const_true(), 2),
                                      Broadcast::make(const_true(), 2), 2);
        Expr flat = flatten_nested_ramps(nested_bool);
        if (flat.type() != UInt(1, 4)) {
            std::cout << "flatten_nested_ramps on nested bool ramp failed: " << flat << "\n";
            return 1;
        }
    }

    printf("Success!\n");
    return 0;
}
