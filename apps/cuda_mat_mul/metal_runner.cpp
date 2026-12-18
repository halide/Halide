// The Metal counterpart of runner.cpp. There is no Metal library to compare
// against from C++, so this checks and times the Halide filters only; the
// table in mat_mul_generator.cpp has Metal Performance Shaders numbers taken
// on the same machine.
#include "Halide.h"

#include "HalideBuffer.h"
#include "halide_benchmark.h"
#include <cstdio>

#include "mat_mul_metal_f16.h"
#include "mat_mul_metal_f16_acc16.h"

using Halide::float16_t;
using Halide::Runtime::Buffer;

namespace {

template<typename C, typename Filter>
bool row(const char *name, int size, int modulus, Filter filter) {
    Buffer<float16_t, 2> Ab(size, size), Bb(size, size);
    Buffer<C, 2> Cb(size, size);
    Ab.for_each_value([&](float16_t &v) { v = float16_t(rand() % modulus); });
    Bb.for_each_value([&](float16_t &v) { v = float16_t(rand() % modulus); });
    Ab.set_host_dirty();
    Bb.set_host_dirty();

    if (filter(Ab.raw_buffer(), Bb.raw_buffer(), Cb.raw_buffer()) != 0) {
        printf("%s: filter returned an error\n", name);
        return false;
    }
    Cb.copy_to_host();

    // The operands are small integers, so every dot product is exact and the
    // result can be checked for equality. The strides are coprime with the
    // tile sizes, so the samples land at varying offsets within a tile.
    for (int y = 0; y < size; y += 97) {
        for (int x = 0; x < size; x += 89) {
            double correct = 0;
            for (int k = 0; k < size; k++) {
                correct += (double)Ab(x, k) * (double)Bb(k, y);
            }
            if ((double)Cb(x, y) != correct) {
                printf("%s: bad result at %d %d: %f != %f\n",
                       name, x, y, (double)Cb(x, y), correct);
                return false;
            }
        }
    }

    double t = Halide::Tools::benchmark(10, 10, [&]() {
        filter(Ab.raw_buffer(), Bb.raw_buffer(), Cb.raw_buffer());
        Cb.device_sync();
    });
    printf("  Halide %-12s %9.0f GFlop/s\n", name,
           2.0 * size * size * size / t * 1e-9);
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    int size = 1024;
    if (argc > 1) {
        size = atoi(argv[1]);
    }

    int failures = 0;
    failures += !row<float>("f16 -> f32", size, 4, mat_mul_metal_f16);
    // Zeros and ones, so that the dot products stay under 2048, the largest
    // integer half precision represents exactly.
    failures += !row<float16_t>("f16 -> f16", size, 2, mat_mul_metal_f16_acc16);

    if (failures) {
        printf("%d configuration(s) failed\n", failures);
        return 1;
    }
    printf("Success!\n");
    return 0;
}
