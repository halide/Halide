#include "Halide.h"
#include "expect_user_error.h"
#include <stdio.h>

using namespace Halide;

int main(int argc, char **argv) {
    return error_test("expanding_reduction", "inductive function reference outside of a select", []() {
        Func f, g;
        Var x, y;
        RDom r(0, 100);

        // This reduction recursively expands its bounds. The
        // initialization step will evaluate y from -1 to 101, and the
        // update step will use y from 0 to 100. Faulty bounds inference
        // might get this wrong.

        // This behavior is disallowed.
        ImageParam input(Int(32), 2);
        f(x, y) = input(x, y);
        f(r, y) = f(r, y - 1) + f(r, y + 1);
        g(x, y) = f(x, y);
        f.compute_root();
        g.compile_jit();
    });
}
