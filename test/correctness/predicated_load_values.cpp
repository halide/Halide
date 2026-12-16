#include "Halide.h"

#include <cstdio>

using namespace Halide;

// Observe inactive lanes directly, without a tail store masking the result.
template<typename T>
bool check_load(int lanes, int stride) {
    Var x;
    Buffer<T> input(2 * lanes);
    for (int i = 0; i < input.width(); i++) {
        input(i) = static_cast<T>(i + 1);
    }

    Expr index = stride < 0 ? (input.width() - 1) + x * stride : x * stride;
    Expr load = input(index);
    Func output;
    output(x) = load.as<Internal::Call>()->with_additional_predicate(x % 3 != 1);
    output.vectorize(x, lanes);
    Buffer<T> result = output.realize({lanes});
    for (int i = 0; i < lanes; i++) {
        const int offset = stride < 0 ? input.width() - 1 : 0;
        const T expected = i % 3 == 1 ? 0 : input(offset + i * stride);
        if (result(i) != expected) {
            fprintf(stderr, "Stride %d, lane %d of %d: expected %g, got %g\n",
                    stride, i, lanes, (double)expected, (double)result(i));
            return false;
        }
    }
    return true;
}

int main(int argc, char **argv) {
    if (!check_load<uint8_t>(8, 1) ||
        !check_load<float>(32, 1) ||
        !check_load<float>(32, 2) ||
        !check_load<float>(32, -2)) {
        return 1;
    }
    printf("Success!\n");
    return 0;
}
