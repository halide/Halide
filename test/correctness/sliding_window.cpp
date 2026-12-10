#include "Halide.h"
#include <algorithm>
#include <climits>
#include <stdio.h>

using namespace Halide;

int count = 0;
extern "C" HALIDE_EXPORT_SYMBOL int call_counter(int x, int y) {
    count++;
    return 0;
}
HalideExtern_2(int, call_counter, int, int);

extern "C" void *my_malloc(JITUserContext *, size_t x) {
    printf("Malloc wasn't supposed to be called!\n");
    exit(1);
}

// The range of the first coordinate of the stores traced.
int min_stored = 0, max_stored = 0;
int record_stored_range(JITUserContext *, const halide_trace_event_t *e) {
    if (e->event == halide_trace_store) {
        for (int l = 0; l < e->lanes; l++) {
            min_stored = std::min(min_stored, e->coordinates[l]);
            max_stored = std::max(max_stored, e->coordinates[l]);
        }
    }
    return 0;
}

// Reports the size of a producer's allocation, or 0 if it isn't constant.
class AllocationSizeOf : public Internal::IRMutator {
    const std::string producer;

    using IRMutator::visit;

    Internal::Stmt visit(const Internal::Allocate *op) override {
        if (op->name == producer) {
            int64_t total = 1;
            for (const auto &e : op->extents) {
                total *= Internal::as_const_int(e).value_or(0);
            }
            size = (int)total;
        }
        return IRMutator::visit(op);
    }

public:
    int size = 0;

    AllocationSizeOf(std::string producer)
        : producer(std::move(producer)) {
    }
};

int main(int argc, char **argv) {
    Var x, y;

    if (get_jit_target_from_environment().arch == Target::WebAssembly) {
        printf("[SKIP] WebAssembly JIT does not support custom allocators.\n");
        return 0;
    }

    for (auto store_in : {MemoryType::Heap, MemoryType::Register}) {
        count = 0;
        Func f, g;

        f(x) = call_counter(x, 0);
        g(x) = f(x) + f(x - 1);

        f.store_root().compute_at(g, x).store_in(store_in);

        // Test that sliding window works when specializing.
        g.specialize(g.output_buffer().dim(0).min() == 0);

        Buffer<int> im = g.realize({100});

        // f should be able to tell that it only needs to compute each value once
        if (count != 101) {
            printf("f was called %d times instead of %d times\n", count, 101);
            return 1;
        }
    }

    // Try two producers used by the same consumer.
    for (auto store_in : {MemoryType::Heap, MemoryType::Register}) {
        count = 0;
        Func f, g, h;

        f(x) = call_counter(2 * x + 0, 0);
        g(x) = call_counter(2 * x + 1, 0);
        h(x) = f(x) + f(x - 1) + g(x) + g(x - 1);

        f.store_root().compute_at(h, x).store_in(store_in);
        g.store_root().compute_at(h, x).store_in(store_in);

        Buffer<int> im = h.realize({100});
        if (count != 202) {
            printf("f was called %d times instead of %d times\n", count, 202);
            return 1;
        }
    }

    // Try a sequence of two sliding windows.
    for (auto store_in : {MemoryType::Heap, MemoryType::Register}) {
        count = 0;
        Func f, g, h;

        f(x) = call_counter(2 * x + 0, 0);
        g(x) = f(x) + f(x - 1);
        h(x) = g(x) + g(x - 1);

        f.store_root().compute_at(h, x).store_in(store_in);
        g.store_root().compute_at(h, x).store_in(store_in);

        Buffer<int> im = h.realize({100});
        if (count != 102) {
            printf("f was called %d times instead of %d times\n", count, 102);
            return 1;
        }
    }

    // Try again where there's a containing stage
    for (auto store_in : {MemoryType::Heap, MemoryType::Register}) {
        count = 0;
        Func f, g, h;
        f(x) = call_counter(x, 0);
        g(x) = f(x) + f(x - 1);
        h(x) = g(x);

        f.store_root().compute_at(g, x).store_in(store_in);
        g.compute_at(h, x);

        Buffer<int> im = h.realize({100});
        if (count != 101) {
            printf("f was called %d times instead of %d times\n", count, 101);
            return 1;
        }
    }

    // Add an inner vectorized dimension.
    for (auto store_in : {MemoryType::Heap, MemoryType::Register}) {
        count = 0;
        Func f, g, h;
        Var c;
        f(x, c) = call_counter(x, c);
        g(x, c) = f(x + 1, c) - f(x, c);
        h(x, c) = g(x, c);

        f.store_root()
            .compute_at(h, x)
            .store_in(store_in)
            .reorder(c, x)
            .reorder_storage(c, x)
            .bound(c, 0, 4)
            .vectorize(c);

        g.compute_at(h, x);

        h.reorder(c, x).reorder_storage(c, x).bound(c, 0, 4).vectorize(c);

        Buffer<int> im = h.realize({100, 4});
        if (count != 404) {
            printf("f was called %d times instead of %d times\n", count, 404);
            return 1;
        }
    }

    // Now try with a reduction
    {
        count = 0;
        RDom r(0, 100);
        Func f, g;

        f(x, y) = 0;
        f(r, y) = call_counter(r, y);
        f.store_root().compute_at(g, y);

        g(x, y) = f(x, y) + f(x, y - 1);

        Buffer<int> im = g.realize({10, 10});

        // For each value of y, f should be evaluated over (0 .. 100) in
        // x, and (y .. y-1) in y. Sliding window optimization means that
        // we can skip the y-1 case in all but the first iteration.
        if (count != 100 * 11) {
            printf("f was called %d times instead of %d times\n", count, 100 * 11);
            return 1;
        }
    }

    {
        // Now try sliding over multiple dimensions at once
        Func f, g;

        count = 0;
        f(x, y) = call_counter(x, y);
        g(x, y) = f(x - 1, y) + f(x, y) + f(x, y - 1);
        f.store_root().compute_at(g, x);

        Buffer<int> im = g.realize({10, 10});

        if (count != 11 * 11) {
            printf("f was called %d times instead of %d times\n", count, 11 * 11);
            return 1;
        }
    }

    {
        Func f, g;

        // Now a trickier example. In order for this to work, Halide would have to slide diagonally. We don't handle this.
        count = 0;
        f(x, y) = call_counter(x, y);
        // When x was two smaller the second term was computed. When y was two smaller the third term was computed.
        g(x, y) = f(x + y, x - y) + f((x - 2) + y, (x - 2) - y) + f(x + (y - 2), x - (y - 2));
        f.store_root().compute_at(g, x);

        Buffer<int> im = g.realize({10, 10});
        if (count != 1500) {
            printf("f was called %d times instead of %d times\n", count, 1500);
            return 1;
        }
    }

    {
        // Now make sure Halide folds the example in Func.h down to a stack allocation
        Func f, g;
        f(x, y) = x * y;
        g(x, y) = f(x, y) + f(x + 1, y) + f(x, y + 1) + f(x + 1, y + 1);
        f.store_at(g, y).compute_at(g, x);
        g.jit_handlers().custom_malloc = my_malloc;
        Buffer<int> im = g.realize({10, 10});
    }

    {
        // Sliding where the footprint is actually fixed over the loop
        // var. Everything in the producer should be computed in the
        // first iteration.
        Func f, g;

        f(x) = call_counter(x, 0);
        g(x) = f(0) + f(5);

        f.store_root().compute_at(g, x);

        count = 0;
        Buffer<int> im = g.realize({100});

        // f should be able to tell that it only needs to compute each value once
        if (count != 6) {
            printf("f was called %d times instead of %d times\n", count, 6);
            return 1;
        }
    }

    for (auto store_in : {MemoryType::Heap, MemoryType::Register}) {
        // Sliding where we only need a new value every third iteration of the consumer.
        Func f, g;

        f(x) = call_counter(x, 0);
        g(x) = f(x / 3);

        f.store_root().compute_at(g, x).store_in(store_in);

        count = 0;
        Buffer<int> im = g.realize({100});

        // f should be able to tell that it only needs to compute each value once
        if (count != 34) {
            printf("f was called %d times instead of %d times\n", count, 34);
            return 1;
        }
    }

    for (auto store_in : {MemoryType::Heap, MemoryType::Register}) {
        // Sliding where we only need a new value every third iteration of the consumer.
        // This test checks that we don't ask for excessive bounds.
        ImageParam f(Int(32), 1);
        Func g;

        g(x) = f(x / 3);

        Var xo;
        g.split(x, xo, x, 10);
        f.in().store_at(g, xo).compute_at(g, x).store_in(store_in);

        Buffer<int> buf(33);
        f.set(buf);

        Buffer<int> im = g.realize({98});
    }

    for (auto store_in : {MemoryType::Heap, MemoryType::Register}) {
        // Sliding with an unrolled producer
        Var x, xi;
        Func f, g;

        f(x) = call_counter(x, 0) + x * x;
        g(x) = f(x) + f(x - 1);

        g.split(x, x, xi, 10);
        f.store_root().compute_at(g, x).store_in(store_in).unroll(x);

        count = 0;
        Buffer<int> im = g.realize({100});

        if (count != 101) {
            printf("f was called %d times instead of %d times\n", count, 101);
            return 1;
        }
    }

    {
        // Sliding with a vectorized producer and consumer.
        count = 0;
        Func f, g;
        f(x) = call_counter(x, 0);
        g(x) = f(x + 1) + f(x - 1);

        f.store_root().compute_at(g, x).vectorize(x, 4);
        g.vectorize(x, 4);

        Buffer<int> im = g.realize({100});
        if (count != 104) {
            printf("f was called %d times instead of %d times\n", count, 104);
            return 1;
        }
    }

    {
        // Sliding with a vectorized producer and consumer, in registers.
        count = 0;
        Func f, g;
        f(x) = call_counter(x, 0);
        g(x) = f(x + 1) + f(x - 1);

        f.store_root().compute_at(g, x).store_in(MemoryType::Register).vectorize(x, 4);
        g.vectorize(x, 4, TailStrategy::RoundUp);

        Buffer<int> im = g.realize({100});
        if (count != 104) {
            printf("f was called %d times instead of %d times\n", count, 104);
            return 1;
        }
    }

    {
        // A sequence of stencils, all computed at the output.
        count = 0;
        Func f, g, h, u, v;
        f(x, y) = call_counter(x, y);
        g(x, y) = f(x, y - 1) + f(x, y + 1);
        h(x, y) = g(x - 1, y) + g(x + 1, y);
        u(x, y) = h(x, y - 1) + h(x, y + 1);
        v(x, y) = u(x - 1, y) + u(x + 1, y);

        u.compute_at(v, y);
        h.store_root().compute_at(v, y);
        g.store_root().compute_at(v, y);
        f.store_root().compute_at(v, y);

        v.realize({10, 10});
        if (count != 14 * 14) {
            printf("f was called %d times instead of %d times\n", count, 14 * 14);
            return 1;
        }
    }

    {
        // A sequence of stencils, sliding computed at the output.
        count = 0;
        Func f, g, h, u, v;
        f(x, y) = call_counter(x, y);
        g(x, y) = f(x, y - 1) + f(x, y + 1);
        h(x, y) = g(x - 1, y) + g(x + 1, y);
        u(x, y) = h(x, y - 1) + h(x, y + 1);
        v(x, y) = u(x - 1, y) + u(x + 1, y);

        u.compute_at(v, y);
        h.store_root().compute_at(v, y);
        g.compute_at(h, y);
        f.store_root().compute_at(v, y);

        v.realize({10, 10});
        if (count != 14 * 14) {
            printf("f was called %d times instead of %d times\n", count, 14 * 14);
            return 1;
        }
    }

    {
        // Sliding a func that has a boundary condition before the beginning
        // of the loop. This needs an explicit warmup before we start sliding.
        count = 0;
        Func f, g;
        f(x) = call_counter(x, 0);
        g(x) = f(max(x, 3));

        f.store_root().compute_at(g, x);

        g.realize({10});
        if (count != 7) {
            printf("f was called %d times instead of %d times\n", count, 7);
            return 1;
        }
    }

    {
        // Sliding a func that has a boundary condition on both sides.
        count = 0;
        Func f, g, h;
        f(x) = call_counter(x, 0);
        g(x) = f(clamp(x, 0, 9));
        h(x) = g(x - 1) + g(x + 1);

        f.store_root().compute_at(h, x);
        g.store_root().compute_at(h, x);

        h.realize({10});
        if (count != 10) {
            printf("f was called %d times instead of %d times\n", count, 10);
            return 1;
        }
    }

    {
        // Sliding in registers over two loops at once. A window in registers
        // can't span a loop of non-constant extent, so f can slide over x but
        // not also over yi.
        Var yo, yi;
        Func f, g;
        f(x, y) = x * 3 + y;
        g(x, y) = f(x, y) + f(x - 1, y) + f(x, y - 1);

        g.split(y, yo, yi, 4);
        f.store_at(g, yo).compute_at(g, x).store_in(MemoryType::Register);

        Buffer<int> im = g.realize({12, 12});
        for (int y = 0; y < im.height(); y++) {
            for (int x = 0; x < im.width(); x++) {
                int c = (x * 3 + y) + ((x - 1) * 3 + y) + (x * 3 + y - 1);
                if (im(x, y) != c) {
                    printf("g(%d, %d) = %d instead of %d\n", x, y, im(x, y), c);
                    return 1;
                }
            }
        }
    }

    {
        // A consumer that clamps its coordinate, so that the region required
        // of the producer is flat for a while and then starts moving. The loop
        // can't be rewound to warm this up, because rewinding it doesn't move
        // the window; it has to warm up on the first iteration instead.
        Func f, g;
        f(x, y) = x * 3 + y;
        g(x, y) = f(max(x, 4), y) + f(max(x, 4) + 2, y);

        f.store_root().compute_at(g, x);

        Buffer<int> im = g.realize({15, 15});
        for (int y = 0; y < im.height(); y++) {
            for (int x = 0; x < im.width(); x++) {
                int c = std::max(x, 4) * 3 + y + (std::max(x, 4) + 2) * 3 + y;
                if (im(x, y) != c) {
                    printf("g(%d, %d) = %d instead of %d\n", x, y, im(x, y), c);
                    return 1;
                }
            }
        }
    }

    {
        // Sliding a producer along the outer loop of a pair of outputs fused
        // together with compute_with. Previously triggered an internal compiler
        // error referencing a missing .loop_min symbol on the fused loop.
        count = 0;
        Func f, g1, g2;
        f(x, y) = call_counter(x, y);
        g1(x, y) = f(x, y - 1) + f(x, y + 1);
        g2(x, y) = f(x, y - 1) - f(x, y + 1);

        f.store_root().compute_at(g1, y);
        g2.compute_with(g1, x);

        Pipeline({g1, g2}).realize({10, 10});

        // f spans y in [-1, 10], so 12 rows of 10 = 120 calls when slid.
        if (count != 120) {
            printf("f was called %d times instead of %d times\n", count, 120);
            return 1;
        }
    }

    {
        // Sliding a cascade of filters. Halide needs bounds propagation
        // to prove that the innermost filters have monotonic bounds.
        count = 0;
        Func f1, f2, f3, f4, g;
        f1(x) = call_counter(x, 0);
        f2(x) = f1(0) + f1(x);
        f3(x) = f2(0) + f2(x);
        f4(x) = f3(0) + f3(x);
        g(x) = f4(0) + f4(x);
        f1.store_root().compute_at(g, x);
        f2.store_root().compute_at(g, x);
        f3.store_root().compute_at(g, x);
        f4.store_root().compute_at(g, x);
        g.bound(x, 0, 10);

        g.realize({10});
        // f1 spans x in [0, 9], so 10 calls when slid.
        if (count != 10) {
            printf("f1 was called %d times instead of %d times\n", count, 10);
            return 1;
        }
    }

    {
        // Two funcs sliding over the same loop, where one consumes the other,
        // and the outer func also consumes both. Both need to warm up their
        // windows, but over different numbers of iterations.
        // Sliding warms up its window by computing a little more than is
        // required at the edges, so give the input some slack.
        Buffer<int> input(9, 9);
        input.set_min(-4, -4);
        input.fill([](int x, int y) { return x * 100 + y; });

        Var yo, yi;
        Func f, g, h;
        f(x, y) = input(x, y);
        g(x, y) = (f(x + 1, y) + f(x - 1, y)) * 2;
        h(x, y) = (f(x + 1, y) + f(x - 1, y)) + (g(x + 1, y) + g(x - 1, y));

        h.never_partition_all().split(y, yo, yi, 1, TailStrategy::RoundUp);
        h.output_buffer().dim(0).set_bounds(0, 1).dim(1).set_bounds(0, 1);
        f.never_partition_all().store_at(h, yo).compute_at(h, x);
        g.never_partition_all().store_root().compute_at(h, x);

        Buffer<int> im = h.realize({1, 1});
        // f(x, y) = 100x + y, so g(x, y) = 400x + 4y, and
        // h(0, 0) = (100 + -100) + (400 + -400) = 0. Any coordinate mix-up
        // moves this, unlike a constant input.
        int correct = 0;
        if (im(0, 0) != correct) {
            printf("h(0, 0) = %d instead of %d\n", im(0, 0), correct);
            return 1;
        }
    }

    {
        // g is computed inside h's production and slides over the outermost
        // loop, while f and h both slide over yi and warm up their windows by
        // rewinding it. g has to start when h's warm-up does - any earlier and
        // it runs extra times, which corrupts its own sliding.
        const int size = 15;
        Var yo, yi;
        Buffer<int> ref;
        for (int slide = 0; slide < 2; slide++) {
            Func f, g, h, out;
            f(x, y) = x * 3 + y;
            g(x, y) = f(x * 2 - 1, y * 2 - 1) + f(x * 2, y * 2 + 2);
            h(x, y) = (f(x, y + 1) + f(x, y - 2)) +
                      (g(x / 2 + 2, y / 2 - 2) + g(x / 2 - 2, y / 2 + 2));
            out(x, y) = h(x * 2 + 1, y * 2 - 2) + h(x * 2 + 1, y * 2 + 2);

            if (slide) {
                out.split(y, yo, yi, 4, TailStrategy::RoundUp);
                f.store_at(out, yo).compute_at(out, yi);
                g.store_at(out, Var::outermost()).compute_at(h, Var::outermost());
                h.store_at(out, yo).compute_at(out, yi);
            } else {
                f.compute_root();
                g.compute_root();
                h.compute_root();
            }

            Buffer<int> im = out.realize({size, size});
            if (!slide) {
                ref = im;
            } else {
                for (int y = 0; y < size; y++) {
                    for (int x = 0; x < size; x++) {
                        if (im(x, y) != ref(x, y)) {
                            printf("out(%d, %d) = %d instead of %d\n",
                                   x, y, im(x, y), ref(x, y));
                            return 1;
                        }
                    }
                }
            }
        }
    }

    {
        // f slides down over yi. The region required of f by h doesn't depend
        // on x, so h slides over x, computing everything on the first x
        // iteration. On later x iterations f is then only required by g, so
        // f's window over yi has to be worked out from that smaller region,
        // or rows that g needs are never computed.
        const int size = 15;
        Var yo, yi;
        Func f, g, h, out;
        f(x, y) = x + y * 32;
        g(x, y) = f(x / 2 - 2, y / 2);
        h(x, y) = f(2 * x, 2 * y);
        out(x, y) = h(7, (14 - y) / 2) + g(2 * (14 - x), 2 * (14 - y));

        out.split(y, yo, yi, 4, TailStrategy::GuardWithIf);
        f.store_at(out, yo).compute_at(out, x);
        g.store_at(out, yi).compute_at(out, x);
        h.store_at(out, yi).compute_at(out, x);

        Buffer<int> im = out.realize({size, size});
        for (int y = 0; y < size; y++) {
            for (int x = 0; x < size; x++) {
                int correct = (14 + ((14 - y) / 2) * 64) + ((12 - x) + (14 - y) * 32);
                if (im(x, y) != correct) {
                    printf("out(%d, %d) = %d instead of %d\n", x, y, im(x, y), correct);
                    return 1;
                }
            }
        }
    }

    {
        // Unrolling h's y loop leaves the two copies of f's clamp sharing an
        // IR node, but f slides differently in each copy, so loop
        // partitioning must only drop the clamp where it's safe in both.
        const int size = 15;
        Param<int> lo, hi;
        Func f, g, h, out;
        f(x, y) = x + clamp(likely(y), lo, hi) * 32;
        g(x, y) = f(x / 2 - 1, y / 2) + f(x / 2 + 1, y / 2);
        h(x, y) = g(7, y / 2 - 2) + g(7, y / 2);
        out(x, y) = h(x / 2 - 1, y / 2);

        f.store_at(h, y).compute_at(g, y).unroll(y, 2, TailStrategy::GuardWithIf);
        g.store_at(out, Var::outermost()).compute_at(h, x);
        h.compute_at(out, Var::outermost()).unroll(y, 2, TailStrategy::GuardWithIf);
        lo.set(0);
        hi.set(14);

        Buffer<int> im = out.realize({size, size});
        auto div2 = [](int a) { return a >= 0 ? a / 2 : -((1 - a) / 2); };
        auto f_ref = [](int a, int b) { return a + std::clamp(b, 0, 14) * 32; };
        auto g_ref = [&](int a, int b) { return f_ref(div2(a) - 1, div2(b)) + f_ref(div2(a) + 1, div2(b)); };
        auto h_ref = [&](int a, int b) { return g_ref(7, div2(b) - 2) + g_ref(7, div2(b)); };
        for (int y = 0; y < size; y++) {
            for (int x = 0; x < size; x++) {
                int correct = h_ref(div2(x) - 1, div2(y));
                if (im(x, y) != correct) {
                    printf("out(%d, %d) = %d instead of %d\n", x, y, im(x, y), correct);
                    return 1;
                }
            }
        }
    }

    {
        // Bounds inference emits a .min/.max let per enclosing loop level, and
        // sliding rewrites each one with a bound valid where it sits. Here acc
        // walks rt carrying step, which slides along it. The panel feeding
        // step is the same for every row, so it can be computed outside the
        // loop over groups of rows, at a different level from step. Either way
        // it is read at one step and nowhere else, so its allocation should be
        // one step's worth, not the whole walk.
        const int W = 8, Y = 4, R = 2, N = 16;
        for (bool panel_outside_row_loop : {false, true}) {
            Var t("t"), yo("yo"), yw("yw"), yi("yi");
            RDom rt(0, N, "rt");
            RDom rx(0, W, "rx");

            Func panel("panel"), step("step"), acc("acc"), out("out");
            panel(x, t) = cast<float>(x + t);
            step(y, t) = 0.f;
            step(y, t) += panel(rx, t) + y;
            acc(x, y) = 0.f;
            acc(x, y) = acc(x, y) * (step(y, rt) - step(y, rt - 1)) + panel(x, rt);
            out(x, y) = acc(x, y);

            out.bound(x, 0, W).bound(y, 0, Y).split(y, yo, yi, Y).compute_root();
            acc.compute_at(out, yo);
            acc.update().split(y, yw, yi, R).reorder(x, yi, yw, rt);
            step.store_at(out, yo).compute_at(acc, yw);
            if (panel_outside_row_loop) {
                panel.compute_at(acc, rt);
            } else {
                panel.compute_at(acc, yw);
            }

            AllocationSizeOf alloc(panel.name());
            out.add_custom_lowering_pass(&alloc, nullptr);
            Buffer<float> result = out.realize({W, Y});

            auto step_of = [&](int yy, int tt) {
                float s = 0;
                for (int j = 0; j < W; j++) {
                    s += (float)(j + tt) + yy;
                }
                return s;
            };
            for (int yy = 0; yy < Y; yy++) {
                for (int j = 0; j < W; j++) {
                    float a = 0;
                    for (int i = 0; i < N; i++) {
                        a = a * (step_of(yy, i) - step_of(yy, i - 1)) + (float)(j + i);
                    }
                    if (result(j, yy) != a) {
                        printf("out(%d, %d) = %f instead of %f\n", j, yy,
                               (double)result(j, yy), a);
                        return 1;
                    }
                }
            }
            if (alloc.size != W) {
                printf("With the panel computed %s it was allocated %d "
                       "elements instead of %d\n",
                       panel_outside_row_loop ? "outside the row loop" : "with everything else",
                       alloc.size, W);
                return 1;
            }
        }
    }

    for (bool unrolled : {false, true}) {
        // A cascade of stencils guarded at the boundary. Every stage slides.
        // Over an unrolled loop, warming up must not change its extent.
        const int N = 32, K = 4;
        count = 0;
        Func in("in");
        in(x) = x * 13 % 17;
        Func prev = BoundaryConditions::constant_exterior(in, 0, {{0, N}});
        std::vector<Func> stages;
        for (int k = 0; k < K; k++) {
            Func s("s" + std::to_string(k));
            s(x) = (prev(x) + select(x < 1, 0, prev(x - 1)) +
                    select(x < 2, 0, prev(x - 2)) + call_counter(x, k));
            stages.push_back(s);
            prev = s;
        }
        Func out("out");
        out(x) = prev(x);
        in.compute_root();
        Var xo, xi;
        if (unrolled) {
            out.split(x, xo, xi, 4).unroll(xi);
        }
        for (Func s : stages) {
            s.store_root().compute_at(out, unrolled ? xi : x);
        }
        Buffer<int> result = out.realize({N});

        std::vector<int> u(N), v(N);
        for (int i = 0; i < N; i++) {
            u[i] = i * 13 % 17;
        }
        for (int k = 0; k < K; k++) {
            for (int i = 0; i < N; i++) {
                v[i] = u[i] + (i >= 1 ? u[i - 1] : 0) + (i >= 2 ? u[i - 2] : 0);
            }
            std::swap(u, v);
        }
        for (int i = 0; i < N; i++) {
            if (result(i) != u[i]) {
                printf("out(%d) = %d instead of %d\n", i, result(i), u[i]);
                return 1;
            }
        }
        if (!unrolled && count != K * N) {
            printf("Cascade of %d stencils made %d calls instead of %d\n", K, count, K * N);
            return 1;
        }
    }

    {
        // h slides over both loops of out. The guard on f's unrolled y loop
        // then compares two expressions that both increase with h's y loop
        // variable, so simplify_correlated_differences rewrites it.
        const int size = 15;
        Func f, g, h, out;
        f(x, y) = x + y * 32;
        g(x, y) = f(x, x);
        h(x, y) = g(2 * y - 1, 2 * x) + f(2 * x + 2, 2 * x);
        out(x, y) = h(x / 2 + 2, y / 2);

        f.store_at(out, y).compute_at(h, y).unroll(y, 2, TailStrategy::GuardWithIf);
        h.store_root().compute_at(out, x);

        Buffer<int> im = out.realize({size, size});
        for (int y = 0; y < size; y++) {
            for (int x = 0; x < size; x++) {
                int hx = x / 2 + 2, hy = y / 2;
                int correct = (2 * hy - 1) * 33 + (2 * hx + 2) + 2 * hx * 32;
                if (im(x, y) != correct) {
                    printf("out(%d, %d) = %d instead of %d\n", x, y, im(x, y), correct);
                    return 1;
                }
            }
        }
    }

    {
        // Sliding over a division by a param of known sign.
        count = 0;
        Param<int> k;
        Func f, g;
        f(x) = call_counter(x, 0);
        Expr i = x / max(k, 1);
        g(x) = f(i) + f(i + 1);
        f.store_root().compute_at(g, x);

        k.set(3);
        g.realize({100});
        // f spans x in [0, 34], so 35 calls when slid.
        if (count != 35) {
            printf("f was called %d times instead of %d times\n", count, 35);
            return 1;
        }
    }

    for (bool up : {true, false}) {
        // Each iteration needs three values of f and two of them are new, so
        // rewinding the loop by one iteration to warm up must only compute
        // the one value of f the first real iteration lacks.
        count = 0;
        Func f, g;
        f(x) = call_counter(x, 0);
        Expr i = up ? 2 * x : 100 - 2 * x;
        g(x) = f(i) + f(i + 1) + f(i + 2);
        f.store_root().compute_at(g, x);
        g.realize({10});
        if (count != 21) {
            printf("Sliding %s: f was called %d times instead of %d times\n",
                   up ? "up" : "down", count, 21);
            return 1;
        }
    }

    for (bool up : {true, false}) {
        // A window held in registers can slide in either direction.
        Func f, g;
        f(x) = x;
        Expr i = up ? x : 100 - x;
        g(x) = f(i - 1) + f(i + 1);
        f.store_root().compute_at(g, x).store_in(MemoryType::Register);
        Buffer<int> out = g.realize({16});
        for (int j = 0; j < 16; j++) {
            int correct = up ? 2 * j : 200 - 2 * j;
            if (out(j) != correct) {
                printf("Sliding in registers %s: out(%d) = %d instead of %d\n",
                       up ? "up" : "down", j, out(j), correct);
                return 1;
            }
        }
    }

    {
        // A window slid in registers must only evaluate the producer for the
        // newly required values.
        Func f, g, h;
        Var yo, yi;
        f(x, y) = x + y;
        g(x, y) = f(x, y) * 2 + 1;
        h(x, y) = g(x + 1, y + 2) + g(x, y + 1);
        f.compute_root();
        h.split(y, yo, yi, 4, TailStrategy::GuardWithIf);
        g.store_at(h, yi).compute_at(h, x).store_in(MemoryType::Register).trace_stores();
        h.jit_handlers().custom_trace = record_stored_range;
        min_stored = INT_MAX;
        max_stored = INT_MIN;
        h.realize({15, 15});
        if (min_stored != 0 || max_stored != 15) {
            printf("g was stored over x in [%d, %d] instead of [0, 15]\n",
                   min_stored, max_stored);
            return 1;
        }
    }

    for (bool named : {false, true}) {
        // Specializing a consumer duplicates the producer computed inside
        // it, and each copy has to slide the same way.
        count = 0;
        Func f, g, h;
        Param<bool> p;
        f(x, y) = call_counter(x, y) + x + y;
        g(x, y) = f(x, y) + f(x, y + 1);
        h(x, y) = g(x, y) * 2;
        g.compute_at(h, y).specialize(p);
        f.store_root().compute_at(g, x);
        if (named) {
            f.slide(h, y);
        }
        for (bool pv : {false, true}) {
            count = 0;
            p.set(pv);
            Buffer<int> out = h.realize({8, 8});
            for (int j = 0; j < 8; j++) {
                for (int i = 0; i < 8; i++) {
                    int correct = 2 * (2 * (i + j) + 1);
                    if (out(i, j) != correct) {
                        printf("Specialized consumer: out(%d, %d) = %d instead of %d\n",
                               i, j, out(i, j), correct);
                        return 1;
                    }
                }
            }
            if (count != 8 * 9) {
                printf("Specialized consumer: f was called %d times instead of %d times\n",
                       count, 8 * 9);
                return 1;
            }
        }
    }

    {
        // Sliding over a division by a param of known sign.
        count = 0;
        Param<int> k;
        Func f, g;
        f(x) = call_counter(x, 0);
        Expr i = x / max(k, 1);
        g(x) = f(i) + f(i + 1);
        f.store_root().compute_at(g, x);

        k.set(3);
        g.realize({100});
        // f spans x in [0, 34], so 35 calls when slid.
        if (count != 35) {
            printf("f was called %d times instead of %d times\n", count, 35);
            return 1;
        }
    }

    {
        // f1 slides over f4's x loop with bounds that depend on f2's
        // bounds, then f2 slides over the enclosing yi loop, which rewrites
        // f2's bounds.
        Buffer<int> outs[2];
        for (int sched = 0; sched < 2; sched++) {
            Var yo, yi;
            Func f0, f1, f2, f3, f4;
            f0(x, y) = clamp(x, 0, 14) * 17 + clamp(y, 0, 14) * 5;
            f1(x, y) = f0(x, x + y + 2) + f0(x - 2, x + y);
            f2(x, y) = f1(select(x < 3, x, x * 2 - 3) + y + 2, y - 1);
            f3(x, y) = f2(x + 1, 7);
            f4(x, y) = f1(29 - y - x, 12 - y) + f3(12 - y, 16 - x) + f3(13 - y, 14 - x);
            f0.compute_root();
            f1.compute_root();
            f2.compute_root();
            f3.compute_root();
            if (sched) {
                f4.split(y, yo, yi, 4, TailStrategy::GuardWithIf);
                f1.store_at(f4, yi).compute_at(f4, x);
                f2.store_at(f4, yo).compute_at(f3, y);
                f3.compute_at(f4, x);
            }
            outs[sched] = f4.realize({15, 15});
        }
        for (int j = 0; j < 15; j++) {
            for (int i = 0; i < 15; i++) {
                if (outs[0](i, j) != outs[1](i, j)) {
                    printf("Nested slides: out(%d, %d) = %d instead of %d\n",
                           i, j, outs[1](i, j), outs[0](i, j));
                    return 1;
                }
            }
        }
    }

    {
        // h slides over g's x loop and then over yi. Its bounds inside the x
        // loop and its bounds around it share a name, and f, computed at yi,
        // reads the outer ones.
        Var yo, yi;
        Func e, f, h, g;
        e(x, y) = x + y;
        f(x, y) = e(x, y) + e(x, y + 1);
        h(x, y) = f(x, y);
        g(x, y) = h(7, y) + h(7, y + 1);
        g.split(y, yo, yi, 4, TailStrategy::GuardWithIf);
        e.store_at(g, yo).compute_at(g, yi);
        f.store_root().compute_at(h, y);
        h.store_at(g, yo).compute_at(g, x);
        Buffer<int> out = g.realize({8, 10});
        for (int j = 0; j < 10; j++) {
            for (int i = 0; i < 8; i++) {
                int correct = 4 * j + 32;
                if (out(i, j) != correct) {
                    printf("Shadowed bounds: out(%d, %d) = %d instead of %d\n",
                           i, j, out(i, j), correct);
                    return 1;
                }
            }
        }
    }

    {
        // p slides over g's y loop, and the rows it requires come partly from
        // c's bounds there, which c sliding over out's x loop later shrinks.
        // p's window must still pick up each iteration where the last one
        // left off.
        Func p, c, g, out;
        p(x, y) = x + 2 * y;
        c(x, y) = p(x, 13 - y);
        g(x, y) = c(0, 10 - y) + p(x, x + y);
        out(x, y) = g(x, 2 * y) + g(x, 2 * y + 3);
        c.store_at(out, y).compute_at(g, y);
        p.store_at(out, x).compute_at(g, y);
        g.compute_at(out, x);
        Buffer<int> buf = out.realize({8, 8});
        auto g_ref = [](int i, int j) {
            return 2 * (j + 3) + i + 2 * (i + j);
        };
        for (int j = 0; j < 8; j++) {
            for (int i = 0; i < 8; i++) {
                int correct = g_ref(i, 2 * j) + g_ref(i, 2 * j + 3);
                if (buf(i, j) != correct) {
                    printf("Window continuity: out(%d, %d) = %d instead of %d\n",
                           i, j, buf(i, j), correct);
                    return 1;
                }
            }
        }
    }

    {
        // g slides its y dimension over out's x loop, inside the if guarding
        // the tail of the split, so it can't slide that dimension again over
        // yo. f's window only covers what each x iteration of g computes.
        Var yo, yi;
        Func f, g, h, out;
        f(x, y) = x + 2 * y;
        g(x, y) = f(7 - y / 2, x);
        h(x, y) = g(7, 16 - y) + g(7, 12 - y);
        out(x, y) = g(7, (14 - y) / 2) + h(x, y / 2 + 2) + h(x, y / 2 - 1);
        out.split(y, yo, yi, 4, TailStrategy::GuardWithIf);
        f.store_at(out, yi).compute_at(g, Var::outermost());
        g.store_root().compute_at(out, x);
        h.store_root().compute_at(out, x);
        Buffer<int> buf = out.realize({8, 15});
        auto g_ref = [](int i, int j) {
            int half = (j - (((j % 2) + 2) % 2)) / 2;
            return 7 - half + 2 * i;
        };
        auto h_ref = [&](int i, int j) {
            return g_ref(7, 16 - j) + g_ref(7, 12 - j);
        };
        for (int j = 0; j < 15; j++) {
            for (int i = 0; i < 8; i++) {
                int correct = g_ref(7, (14 - j) / 2) + h_ref(i, j / 2 + 2) + h_ref(i, j / 2 - 1);
                if (buf(i, j) != correct) {
                    printf("Slid inside an if: out(%d, %d) = %d instead of %d\n",
                           i, j, buf(i, j), correct);
                    return 1;
                }
            }
        }
    }

    {
        // f3's region over x is constant, so it is empty on all but the first
        // iteration. The bounds of its non-monotonic call to f1 over that
        // empty region must not make f1 compute rows f0 doesn't provide.
        Func f0, f1, f3, out;
        f0(x, y) = cast<uint8_t>(x * 3 + y * 7);
        f1(x, y) = f0(14 - x, 14 - y);
        f3(x, y) = f1(14 - x, 16 - y) + f1(14 - x, 14 - (select(y < 5, 0, 2) + y) - 1);
        out(x, y) = f3(7, y) * 2 + f1(14 - x, 13 - y);
        f0.store_root().compute_at(out, y);
        f1.store_root().compute_at(out, x);
        f3.store_root().compute_at(out, x);
        Buffer<uint8_t> buf = out.realize({15, 15});
        auto f1_ref = [](int i, int j) {
            return (uint8_t)((14 - i) * 3 + (14 - j) * 7);
        };
        auto f3_ref = [&](int i, int j) {
            return (uint8_t)(f1_ref(14 - i, 16 - j) +
                             f1_ref(14 - i, 14 - ((j < 5 ? 0 : 2) + j) - 1));
        };
        for (int j = 0; j < 15; j++) {
            for (int i = 0; i < 15; i++) {
                uint8_t correct = (uint8_t)(f3_ref(7, j) * 2 + f1_ref(14 - i, 13 - j));
                if (buf(i, j) != correct) {
                    printf("Empty region: out(%d, %d) = %d instead of %d\n",
                           i, j, buf(i, j), correct);
                    return 1;
                }
            }
        }
    }

    {
        // g's region is constant over h's y, so after sliding it's empty for
        // the second unrolled iteration. The region of f inferred from that
        // empty region has a negative extent.
        Func f, g, h;
        f(x, y) = x + 2 * y;
        g(x, y) = f(x, 3 * y) + f(x, 3 * y + 1);
        h(x, y) = g(x, 0) + g(x, 1) + y;
        h.unroll(y, 2);
        g.store_root().compute_at(h, x);
        f.compute_at(g, Var::outermost());
        Buffer<int> buf = h.realize({8, 8});
        for (int j = 0; j < 8; j++) {
            for (int i = 0; i < 8; i++) {
                int correct = 4 * i + 16 + j;
                if (buf(i, j) != correct) {
                    printf("Negative extent: h(%d, %d) = %d instead of %d\n",
                           i, j, buf(i, j), correct);
                    return 1;
                }
            }
        }
    }

    {
        // h's region may be empty on some iterations of yo, but g's region
        // inside h's y loop comes from h's own redefinition of it. f warms up
        // over h's y loop, so g's region there must not be clamped to what it
        // is over all of yo.
        Var yo, yi;
        Func f, g, h, out;
        f(x, y) = cast<uint8_t>(x + 3 * y);
        g(x, y) = f(x, y) + f(x, y - 1);
        g(x, y) += cast<uint8_t>(1);
        h(x, y) = g(x, y);
        out(x, y) = h(x, 13 - y) + h(x, 16 - y);
        out.split(y, yo, yi, 4, TailStrategy::GuardWithIf);
        f.store_at(out, yo).compute_at(g, y);
        g.compute_at(h, x);
        h.store_root().compute_at(out, yo);
        Buffer<uint8_t> buf = out.realize({15, 15});
        auto h_ref = [](int i, int j) {
            return (uint8_t)((i + 3 * j) + (i + 3 * (j - 1)) + 1);
        };
        for (int j = 0; j < 15; j++) {
            for (int i = 0; i < 15; i++) {
                uint8_t correct = (uint8_t)(h_ref(i, 13 - j) + h_ref(i, 16 - j));
                if (buf(i, j) != correct) {
                    printf("Warm-up inside a clamped loop: out(%d, %d) = %d instead of %d\n",
                           i, j, buf(i, j), correct);
                    return 1;
                }
            }
        }
    }

    {
        // f slides over g's y loop, which is rewound to warm it up. f's
        // footprint only moves monotonically from g's loop min on, so on the
        // warm-up iterations both ends of f's region must follow the slid
        // formula rather than the footprint.
        Func f, g, h, out;
        f(x, y) = cast<uint8_t>(x + 3 * y);
        g(x, y) = f(x, 12 - (select(y < 4, 0, 2) + y)) + f(x, 14 - y);
        h(x, y) = g(x, y + 1) + g(x, y);
        out(x, y) = h(x, 7);
        f.store_at(g, Var::outermost()).compute_at(g, x);
        g.store_at(out, y).compute_at(out, x);
        h.compute_at(out, x);
        Buffer<uint8_t> buf = out.realize({15, 15});
        auto g_ref = [](int i, int j) {
            return (uint8_t)((i + 3 * (12 - ((j < 4 ? 0 : 2) + j))) + (i + 3 * (14 - j)));
        };
        for (int j = 0; j < 15; j++) {
            for (int i = 0; i < 15; i++) {
                uint8_t correct = (uint8_t)(g_ref(i, 8) + g_ref(i, 7));
                if (buf(i, j) != correct) {
                    printf("Footprint monotonic from loop min: out(%d, %d) = %d instead of %d\n",
                           i, j, buf(i, j), correct);
                    return 1;
                }
            }
        }
    }

    printf("Success!\n");
    return 0;
}
