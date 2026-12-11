#include "Halide.h"
#include <atomic>
#include <stdio.h>

using namespace Halide;

std::atomic<bool> error_occurred{false};

void halide_error(JITUserContext *ctx, const char *msg) {
    printf("Expected: %s\n", msg);
    error_occurred = true;
}

int main(int argc, char **argv) {
    // conv's explicit bound in x is smaller than its unrolled 8-wide RoundUp split needs, so the
    // bounds assertion at the top of each relu tile always fails, and the unrolled stores to conv
    // after it are provably out of bounds. The simplifier must keep the assertion even though the
    // code after it is unreachable.
    const int CI = 16, CO = 16, W = 8, H = 2;
    ImageParam input(Float(32), 3, "input"), filter(Float(32), 3, "filter"), bias(Float(32), 1, "bias");
    Var c("c"), x("x"), y("y");
    Func conv("conv"), relu("relu");
    RDom r(0, CI, 0, 3);
    conv(c, x, y) = bias(c);
    conv(c, x, y) += filter(c, r.y, r.x) * input(r.x, x + r.y, y);
    relu(c, x, y) = max(0, conv(c, x, y));

    Var co("co"), ci("ci"), xo("xo"), xi("xi"), cio("cio"), cii("cii");
    relu.split(c, co, ci, 16, TailStrategy::ShiftInwards)
        .split(ci, cio, cii, 8, TailStrategy::ShiftInwards)
        .split(x, xo, xi, 4, TailStrategy::GuardWithIf)
        .reorder(cii, cio, xi, xo, y, co)
        .vectorize(cii)
        .unroll(cio)
        .parallel(y);
    conv.bound_extent(c, 16)
        .bound_extent(x, 4)
        .bound_extent(y, 1)
        .split(c, co, ci, 8, TailStrategy::RoundUp)
        .split(ci, cio, cii, 8, TailStrategy::RoundUp)
        .split(x, xo, xi, 8, TailStrategy::RoundUp)
        .reorder(cii, cio, xi, co, xo, y)
        .vectorize(cii)
        .unroll(cio)
        .unroll(xi);
    conv.update()
        .split(c, co, ci, 8, TailStrategy::GuardWithIf)
        .vectorize(ci);
    conv.compute_at(relu, xo);

    Buffer<float> in(CI, W + 2, H), filt(CO, 3, CI), b(CO);
    in.fill(1.0f);
    filt.fill(1.0f);
    b.fill(1.0f);
    input.set(in);
    filter.set(filt);
    bias.set(b);

    relu.jit_handlers().custom_error = halide_error;
    relu.realize({CO, W, H});

    if (!error_occurred) {
        printf("There was supposed to be an error\n");
        return 1;
    }

    printf("Success!\n");
    return 0;
}
