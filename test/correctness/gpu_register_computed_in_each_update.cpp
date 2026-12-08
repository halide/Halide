#include "Halide.h"
#include <stdio.h>

using namespace Halide;

int main(int argc, char **argv) {
    Target target = get_jit_target_from_environment();
    if (!target.has_gpu_feature()) {
        printf("[SKIP] No GPU target enabled.\n");
        return 0;
    }

    Func in("in"), g("g"), f("f"), out("out");
    Var x("x"), y("y"), xo("xo"), xi("xi"), bx("bx"), by("by"), tx("tx"), ty("ty");

    in(x, y) = x + y * 1000;
    g(x, y) = in(x, y) * 2;
    f(x, y) = 0;
    f(x, y) += g(x, y);
    f(x, y) += g(x, y) * 3;
    out(x, y) = f(x, y);

    out.gpu_tile(x, y, bx, by, tx, ty, 16, 2);
    f.compute_at(out, bx).store_in(MemoryType::GPUShared);
    for (int s = 0; s < 2; s++) {
        f.update(s).split(x, xo, xi, 16).gpu_threads(xi);
    }
    // A LoopLevel without a stage index matches the thread loop of every update
    // stage, so g gets a register realization in each of them. The copies live
    // under differently named loops over the same thread dimension and must be
    // coalesced into one register allocation.
    g.compute_at(f, xi).store_in(MemoryType::Register);
    in.compute_root();

    Buffer<int> result = out.realize({64, 8}, target);
    for (int y = 0; y < result.height(); y++) {
        for (int x = 0; x < result.width(); x++) {
            int correct = 8 * (x + y * 1000);
            if (result(x, y) != correct) {
                printf("result(%d, %d) = %d instead of %d\n", x, y, result(x, y), correct);
                return 1;
            }
        }
    }

    printf("Success!\n");
    return 0;
}
