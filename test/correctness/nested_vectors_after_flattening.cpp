#include "Halide.h"

#include <algorithm>
#include <cstdio>

using namespace Halide;

// The simplifier can turn a flat predicated load with a lane-repeating index
// back into a load of a nested vector index. If that happens after nested
// ramps are flattened, the nested vector must still not reach codegen.

int floor_div(int a, int b) {
    return (a >= 0) ? a / b : -((-a + b - 1) / b);
}

uint8_t ref_f2(int x, int y) {
    return (uint8_t)(floor_div(std::max(x, -3), 2) * 3 + y);
}

int main(int argc, char **argv) {
    Var x, y, yo, yi;
    Func f1, f2, f3, f4;
    RDom r(0, 3);
    f1(x, y) = cast<uint8_t>(x * 3 + y);
    f2(x, y) = f1(max(x, -3) / 2, y);
    f3(x, y) = f2(min(x, 5) * 2, y) + f2(x * 2 - 2, y) + f2(x * 2 - 1, y);
    f3(r, y) += cast<uint8_t>(2);
    f4(x, y) = f3(-x - y, y);

    f4.split(y, yo, yi, 2);
    f1.compute_at(f2, Var::outermost());
    f2.compute_at(f4, yo).vectorize(x, 4, TailStrategy::GuardWithIf);

    Buffer<uint8_t> out = f4.realize({16, 16});
    for (int y = 0; y < out.height(); y++) {
        for (int x = 0; x < out.width(); x++) {
            int fx = -x - y;
            uint8_t correct = ref_f2(std::min(fx, 5) * 2, y) +
                              ref_f2(fx * 2 - 2, y) +
                              ref_f2(fx * 2 - 1, y) +
                              ((fx >= 0 && fx < 3) ? 2 : 0);
            if (out(x, y) != correct) {
                printf("out(%d, %d) = %d instead of %d\n", x, y, out(x, y), correct);
                return 1;
            }
        }
    }

    printf("Success!\n");
    return 0;
}
