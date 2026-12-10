#include "Halide.h"

using namespace Halide;

// Total reductions of vectors whose lane count is not a power of two.
int main(int argc, char **argv) {
    Target target = get_jit_target_from_environment();
    if (!target.has_gpu_feature()) {
        printf("[SKIP] No GPU target enabled.\n");
        return 0;
    }
    if (target.has_feature(Target::Metal) || target.has_feature(Target::WebGPU)) {
        printf("[SKIP] Atomics are not supported on Metal or WebGPU.\n");
        return 0;
    }
    if (target.has_feature(Target::Vulkan)) {
        printf("[SKIP] VectorReduce is not supported inside Vulkan kernels.\n");
        return 0;
    }

    for (int n : {3, 6, 12, 16}) {
        for (int op = 0; op < 3; op++) {
            Var x("x"), y("y");
            Func in("in");
            in(x, y) = x * 7 + y * 3 + 1;
            in.compute_root().gpu_blocks(y).gpu_threads(x);

            RDom r(0, n);
            Expr v = in(r, y);
            Func f("f");
            if (op == 0) {
                f(y) = 0;
                f(y) += v;
            } else if (op == 1) {
                f(y) = std::numeric_limits<int>::min();
                f(y) = max(f(y), -v);
            } else {
                f(y) = std::numeric_limits<int>::max();
                f(y) = min(f(y), v);
            }
            f.compute_root().gpu_blocks(y);
            f.update().atomic().vectorize(r).gpu_blocks(y);

            Buffer<int> out = f.realize({8});
            for (int j = 0; j < 8; j++) {
                int correct = op == 0 ? 0 : op == 1 ? std::numeric_limits<int>::min() :
                                                      std::numeric_limits<int>::max();
                for (int i = 0; i < n; i++) {
                    int val = i * 7 + j * 3 + 1;
                    if (op == 0) {
                        correct += val;
                    } else if (op == 1) {
                        correct = std::max(correct, -val);
                    } else {
                        correct = std::min(correct, val);
                    }
                }
                if (out(j) != correct) {
                    printf("n = %d, op = %d: out(%d) = %d instead of %d\n", n, op, j, out(j), correct);
                    return 1;
                }
            }
        }
    }

    printf("Success!\n");
    return 0;
}
