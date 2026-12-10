#include "Halide.h"

using namespace Halide;

int main(int argc, char **argv) {
    Target target = get_jit_target_from_environment();
    if (!target.has_feature(Target::CUDA)) {
        printf("[SKIP] Test only applies to CUDA.\n");
        return 0;
    }

    for (Type t : {Float(16), BFloat(16)}) {
        if (!target.supports_type(t)) {
            continue;
        }
        if (t.is_bfloat() && !target.has_feature(Target::CUDATileIR)) {
            // TODO: The PTX backend fails an LLVM assertion on bfloat16 math.
            continue;
        }
        Func f;
        Var x, xo, xi;
        f(x) = cast<float>(cast(t, x) * cast(t, 1.5f) + cast(t, 0.25f));
        f.gpu_tile(x, xo, xi, 16);
        Buffer<float> out = f.realize({16});
        for (int i = 0; i < 16; i++) {
            // All intermediates are exactly representable in both types.
            float correct = i * 1.5f + 0.25f;
            if (out(i) != correct) {
                printf("%s: out(%d) = %f instead of %f\n",
                       t == Float(16) ? "float16" : "bfloat16", i, out(i), correct);
                return 1;
            }
        }
    }

    printf("Success!\n");
    return 0;
}
