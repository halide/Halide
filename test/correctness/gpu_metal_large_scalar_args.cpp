#include "Halide.h"

#include <cstdio>
#include <vector>

using namespace Halide;

namespace {

// Builds a kernel whose scalar arguments take num_words * 4 + num_bytes bytes
// (plus whatever the pipeline itself passes) and checks that the kernel sees
// the values that were set.
bool check(int num_words, int num_bytes) {
    std::vector<Param<uint32_t>> words(num_words);
    std::vector<Param<uint8_t>> bytes(num_bytes);

    Expr sum = cast<uint32_t>(0);
    for (auto &p : words) {
        p.set(1);
        sum += p;
    }
    for (auto &p : bytes) {
        p.set(1);
        sum += cast<uint32_t>(p);
    }

    Var x, xo, xi;
    Func f;
    f(x) = sum + cast<uint32_t>(x);
    f.gpu_tile(x, xo, xi, 8);

    Buffer<uint32_t> out = f.realize({8});
    out.copy_to_host();

    const uint32_t expected = (uint32_t)(num_words + num_bytes);
    for (int i = 0; i < out.width(); i++) {
        if (out(i) != expected + (uint32_t)i) {
            printf("num_words = %d, num_bytes = %d: out(%d) = %u instead of %u\n",
                   num_words, num_bytes, i, out(i), expected + (uint32_t)i);
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    if (!get_jit_target_from_environment().has_feature(Target::Metal)) {
        printf("[SKIP] Metal not enabled.\n");
        return 0;
    }

    // The Metal runtime passes the scalar arguments either in a stack buffer of
    // 4096 bytes or in a device buffer, depending on their total size rounded up
    // to a multiple of four. Sweep across that boundary using both word-sized
    // and byte-sized arguments, so that totals which are not a multiple of four
    // are covered too.
    for (int num_words = 1020; num_words <= 1022; num_words++) {
        for (int num_bytes = 0; num_bytes < 4; num_bytes++) {
            if (!check(num_words, num_bytes)) {
                printf("Failed\n");
                return 1;
            }
        }
    }

    printf("Success!\n");
    return 0;
}
