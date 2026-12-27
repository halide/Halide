#include "Halide.h"
#include <stdio.h>

using namespace Halide;

bool error_occurred = false;

void halide_error(JITUserContext *ctx, const char *msg) {
    printf("Expected: %s\n", msg);
    error_occurred = true;
}

int main(int argc, char **argv) {
    Func f("f"), g("g");
    Var x("x");

    f(x) = x;
    g(x) = f(x);

    // Rounding x up to 8 puts half of the unrolled stores to f provably out of
    // bounds, so the code after the bounds assertion is unreachable. The
    // assertion must survive.
    f.compute_root().bound(x, 0, 4).unroll(x, 8, TailStrategy::RoundUp);

    g.jit_handlers().custom_error = halide_error;
    g.realize({8});

    if (!error_occurred) {
        printf("There was supposed to be an error\n");
        return 1;
    }

    printf("Success!\n");
    return 0;
}
