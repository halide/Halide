#include "Halide.h"
#include <stdio.h>

using namespace Halide;
using namespace Halide::Internal;

// Check that every variable used in s other than x is defined by an
// enclosing LetStmt.
void check_vars_defined(const Stmt &s) {
    Scope<> defined;
    visit_with(
        s,
        [&](auto *self, const LetStmt *op) {
            op->value.accept(self);
            ScopedBinding<> bind(defined, op->name);
            op->body.accept(self);
        },
        [&](auto *self, const Variable *op) {
            if (op->name != "x" && !defined.contains(op->name)) {
                internal_error << "Undefined variable " << op->name << " in:\n"
                               << s << "\n";
            }
        });
}

// Check that rewrite_interleavings merges the three stride-three stores in s
// into one store, and that the result is well-formed.
void rewrap_and_check(const Stmt &s) {
    Stmt result = rewrite_interleavings(s);
    check_vars_defined(result);
    bool merged = false;
    visit_with(result, [&](auto *self, const Store *op) {
        merged |= op->value.type().lanes() == 12;
    });
    if (!merged) {
        internal_error << "Stores were not merged:\n"
                       << result << "\n";
    }
    // Simplifying checks that let names are unique.
    simplify(result);
}

int main(int argc, char **argv) {
    Expr x = Variable::make(Int(32), "x");

    // rewrite_interleavings gives every vector let a pair of extra lets holding
    // its even and odd lanes. Those hold half as many lanes as the let they
    // come from, so a deinterleave that wants some other number of lanes must
    // not be rewritten to use them. Here b reads two of a's four lanes, so
    // b.even_lanes wants a single lane, which a.even_lanes cannot provide.
    Expr a = Variable::make(Int(32).with_lanes(4), "a");
    Expr b = Variable::make(Int(32).with_lanes(2), "b");

    Stmt s = Store::make("buf", b, Ramp::make(x, 1, 2));
    s = LetStmt::make("b", Shuffle::make({a}, {0, 2}), s);
    s = LetStmt::make("a", Ramp::make(x, 1, 4), s);

    // Simplifying checks that every variable matches the type of the let that
    // defines it.
    simplify(rewrite_interleavings(s));

    // Three stores with stride three get collected into one interleaving
    // store, which is placed before all of them. The second store is wrapped
    // in a let, so the interleaving store must be wrapped in it too.
    {
        Expr c = Variable::make(Int(32).with_lanes(4), "c");
        Stmt s0 = Store::make("buf", Ramp::make(x, 1, 4), Ramp::make(x, 3, 4));
        Stmt s1 = Store::make("buf", c, Ramp::make(x + 1, 3, 4));
        Stmt s2 = Store::make("buf", Ramp::make(x, 2, 4), Ramp::make(x + 2, 3, 4));
        s1 = LetStmt::make("c", Ramp::make(x * 5, 1, 4), s1);
        Stmt s = Block::make({s0, s1, s2});

        rewrap_and_check(s);
    }

    // The same, but with the last store wrapped in the let.
    {
        Expr c = Variable::make(Int(32).with_lanes(4), "c");
        Stmt s0 = Store::make("buf", Ramp::make(x, 1, 4), Ramp::make(x, 3, 4));
        Stmt s1 = Store::make("buf", Ramp::make(x, 2, 4), Ramp::make(x + 1, 3, 4));
        Stmt s2 = Store::make("buf", c, Ramp::make(x + 2, 3, 4));
        s2 = LetStmt::make("c", Ramp::make(x * 5, 1, 4), s2);
        rewrap_and_check(Block::make({s0, s1, s2}));
    }

    // Unrolled code can wrap each store in its own copy of the same let. The
    // interleaving store should be wrapped in just one of them.
    {
        Expr c = Variable::make(Int(32), "c");
        std::vector<Stmt> stores;
        for (int i = 0; i < 3; i++) {
            Stmt st = Store::make("buf", Ramp::make(c + i, 1, 4), Ramp::make(x + i, 3, 4));
            stores.push_back(LetStmt::make("c", x * 5, st));
        }
        rewrap_and_check(Block::make(stores));
    }

    printf("Success!\n");
    return 0;
}
