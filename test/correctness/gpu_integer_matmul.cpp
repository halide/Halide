#include "Halide.h"
#include <stdio.h>

using namespace Halide;

int main(int argc, char **argv) {
    Target t = get_jit_target_from_environment();
    if (!t.has_feature(Target::CUDA)) {
        printf("[SKIP] CUDA not enabled.\n");
        return 0;
    }

    // An integer matrix multiply with a schedule that cuda_tile_ir would
    // lower to an mma op if it were a floating-point product.
    const int n = 64, tile = 16;
    Buffer<int> A(n, n), B(n, n);
    A.for_each_element([&](int x, int y) { A(x, y) = (x * 3 + y) % 7 - 3; });
    B.for_each_element([&](int x, int y) { B(x, y) = (x + y * 5) % 5 - 2; });

    Var x("x"), y("y"), xi("xi"), yi("yi");
    RVar ko("ko"), ki("ki");
    RDom r(0, n, "r");
    Func prod("prod"), out("out");
    prod(x, y) = 0;
    prod(x, y) += A(x, r) * B(r, y);
    out(x, y) = prod(x, y);

    out.bound(x, 0, n).bound(y, 0, n);
    out.tile(x, y, xi, yi, tile, tile).gpu_blocks(x, y).gpu_threads(xi, yi);
    prod.compute_at(out, x)
        .gpu_threads(x, y)
        .update()
        .atomic()
        .split(r, ko, ki, 16)
        .gpu_threads(x, y)
        .reorder(ki, x, y, ko)
        .vectorize(ki);

    Buffer<int> o = out.realize({n, n});
    for (int yy = 0; yy < n; yy++) {
        for (int xx = 0; xx < n; xx++) {
            int correct = 0;
            for (int k = 0; k < n; k++) {
                correct += A(xx, k) * B(k, yy);
            }
            if (o(xx, yy) != correct) {
                printf("out(%d, %d) = %d instead of %d\n", xx, yy, o(xx, yy), correct);
                return 1;
            }
        }
    }

    printf("Success!\n");
    return 0;
}
