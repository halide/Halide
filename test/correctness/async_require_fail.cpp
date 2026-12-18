#include "Halide.h"
#include "expect_user_error.h"
#include <memory>
#include <stdio.h>

using namespace Halide;

void ignore_error(JITUserContext *, const char *) {
}

int main(int argc, char **argv) {
    if (get_jit_target_from_environment().arch == Target::WebAssembly) {
        printf("[SKIP] WebAssembly JIT does not yet support async().\n");
        return 0;
    }

    {
        // A consumer failure must also fail producer tasks nested more than
        // one level deep, which may be blocked on semaphores the consumer
        // would have released.
        Var x, y;
        Func f, g, h;
        Param<int> fail_row;
        f(x, y) = x + y;
        g(x, y) = f(x + 1, y);
        h(x, y) = require(y != fail_row, g(x - 1, y + 1), "injected failure");
        g.compute_at(h, x).store_root().async();
        f.compute_root();
        Callable c = h.compile_to_callable({fail_row});
        JITUserContext ctx;
        ctx.handlers.custom_error = ignore_error;
        Buffer<int> out(9, 16);
        if (c(&ctx, 3, out) == 0) {
            printf("Expected an error\n");
            return 1;
        }
    }

    return error_test("async_require_fail", "The parameters should add to exactly 7829 but were 1 2", []() {
        const int kPrime1 = 7829;
        const int kPrime2 = 7919;

        Buffer<int> result;
        Param<int> p1, p2;
        Var x;
        Func f, g;
        f(x) = require((p1 + p2) == kPrime1,
                       (p1 + p2) * kPrime2,
                       "The parameters should add to exactly", kPrime1, "but were", p1, p2);
        g(x) = f(x) + f(x + 1);
        f.compute_at(g, x).async();
        // choose values that will fail
        p1.set(1);
        p2.set(2);
        result = g.realize({1});
        (void)result;
    });
}
