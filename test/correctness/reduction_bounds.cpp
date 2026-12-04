#include "Halide.h"
#include "expect_user_error.h"
#include <stdio.h>

using namespace Halide;

int main(int argc, char **argv) {
    return error_test("reduction_bounds", "in an unbounded way", []() {
        Func f("f"), g("g"), h("h");
        Var x("x");
        RDom r(0, 100, "r");

        f(x) = x;

        g(x) = 0;
        g(x) = f(g(x - 1)) + r;

        h(x) = g(x);

        f.compute_at(g, r.x);
        g.compute_root();

        // Use of f is unbounded in g.

        h.realize({100});
    });
}
