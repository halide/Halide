#include "Halide.h"
#include <algorithm>
#include <stdio.h>

using namespace Halide;

enum class Op { Add,
                Min,
                Mul };

// Atomically reduce the rows of a lanes x rows image into a vector of width
// lanes, with one gpu block per row. Add and Min lower to atomic RMW ops,
// and Mul to a compare-and-swap loop.
bool test(Op op, int lanes) {
    const int rows = 16;
    Buffer<int> in(lanes, rows);
    in.for_each_element([&](int x, int y) {
        in(x, y) = op == Op::Mul ? (x + y) % 3 + 1 : x + y * 3;
    });

    Var x("x");
    RDom r(0, rows);
    Func f("f");
    int init = 0;
    switch (op) {
    case Op::Add:
        f(x) = init;
        f(x) += in(x, r);
        break;
    case Op::Min:
        init = 100;
        f(x) = init;
        f(x) = min(f(x), in(x, r) + 50);
        break;
    case Op::Mul:
        init = 1;
        f(x) = init;
        f(x) *= in(x, r);
        break;
    }
    f.bound(x, 0, lanes);
    f.gpu_single_thread();
    f.update().reorder(x, r).atomic().vectorize(x).gpu_blocks(r);

    // Realize into a crop of a larger device allocation, so that writes
    // past the end of the output are detected.
    const int sentinel = 1000;
    Buffer<int> big(lanes + 1);
    big.fill(sentinel);
    big.copy_to_device(get_jit_target_from_environment());
    Buffer<int> out = big.cropped(0, 0, lanes);
    f.realize(out);
    big.set_host_dirty(false);
    big.set_device_dirty(true);
    big.copy_to_host();

    if (big(lanes) != sentinel) {
        printf("op %d, lanes %d: wrote %d past the end of the output\n", (int)op, lanes, big(lanes));
        return false;
    }
    for (int i = 0; i < lanes; i++) {
        int correct = init;
        for (int j = 0; j < rows; j++) {
            switch (op) {
            case Op::Add:
                correct += in(i, j);
                break;
            case Op::Min:
                correct = std::min(correct, in(i, j) + 50);
                break;
            case Op::Mul:
                correct *= in(i, j);
                break;
            }
        }
        if (big(i) != correct) {
            printf("op %d, lanes %d: out(%d) = %d instead of %d\n", (int)op, lanes, i, big(i), correct);
            return false;
        }
    }
    return true;
}

int main(int argc, char **argv) {
    Target t = get_jit_target_from_environment();
    if (!t.has_feature(Target::CUDATileIR)) {
        printf("[SKIP] Vectorized gpu atomics are only supported on cuda_tile_ir.\n");
        return 0;
    }

    for (Op op : {Op::Add, Op::Min, Op::Mul}) {
        for (int lanes : {1, 3, 4}) {
            if (!test(op, lanes)) {
                return 1;
            }
        }
    }

    printf("Success!\n");
    return 0;
}
