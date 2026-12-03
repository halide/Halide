#include "Halide.h"
#include "check_call_graphs.h"

using namespace Halide;

int vectorize_2d_round_up() {
    const int width = 32;
    const int height = 24;

    Func f("f");
    Var x("x"), y("y"), xi("xi"), yi("yi");

    f(x, y) = 3 * x + y;

    f.compute_root()
        .tile(x, y, x, y, xi, yi, 8, 4, TailStrategy::RoundUp)
        .vectorize(xi)
        .vectorize(yi);

    Buffer<int> result = f.realize({width, height});

    auto cmp_func = [](int x, int y) {
        return 3 * x + y;
    };
    if (check_image(result, cmp_func)) {
        return 1;
    }

    return 0;
}

int vectorize_2d_guard_with_if_and_predicate() {
    for (TailStrategy tail_strategy : {TailStrategy::GuardWithIf}) {
        const int width = 33;
        const int height = 22;

        Func f("f");
        Var x("x"), y("y"), xi("xi"), yi("yi");

        f(x, y) = 3 * x + y;

        f.compute_root()
            .tile(x, y, x, y, xi, yi, 8, 4, tail_strategy)
            .vectorize(xi)
            .vectorize(yi);

        Buffer<int> result = f.realize({width, height});

        auto cmp_func = [](int x, int y) {
            return 3 * x + y;
        };
        if (check_image(result, cmp_func)) {
            return 1;
        }
    }
    return 0;
}

int vectorize_2d_inlined_with_update() {
    const int width = 33;
    const int height = 22;

    Func f, inlined;
    Var x("x"), y("y"), xi("xi"), yi("yi");
    RDom r(0, 10, "r");
    inlined(x) = x;
    inlined(x) += r;
    f(x, y) = inlined(x) + 2 * y;

    f.compute_root()
        .tile(x, y, x, y, xi, yi, 8, 4, TailStrategy::GuardWithIf)
        .vectorize(xi)
        .vectorize(yi);

    Buffer<int> result = f.realize({width, height});

    auto cmp_func = [](int x, int y) {
        return x + 2 * y + 45;
    };
    if (check_image(result, cmp_func)) {
        return 1;
    }

    return 0;
}

int vectorize_2d_with_inner_for() {
    const int width = 33;
    const int height = 22;

    Func f;
    Var x("x"), y("y"), c("c"), xi("xi"), yi("yi");
    f(x, y, c) = 3 * x + y + 7 * c;

    f.compute_root()
        .tile(x, y, x, y, xi, yi, 8, 4, TailStrategy::GuardWithIf)
        .reorder(c, xi, yi, x, y)
        .vectorize(xi)
        .vectorize(yi);

    Buffer<int> result = f.realize({width, height, 3});

    auto cmp_func = [](int x, int y, int c) {
        return 3 * x + y + 7 * c;
    };
    if (check_image(result, cmp_func)) {
        return 1;
    }

    return 0;
}

int vectorize_2d_with_compute_at_vectorized() {
    const int width = 16;
    const int height = 16;

    Func f("f"), g("g");
    Var x("x"), y("y");
    f(x, y) = 3 * x + y;
    g(x, y) = f(x, y) + f(x + 1, y);

    Var xi("xi");
    g.split(x, x, xi, 8).vectorize(xi);
    f.compute_at(g, xi).vectorize(x);

    Buffer<int> result = g.realize({width, height});

    auto cmp_func = [](int x, int y) {
        return 6 * x + 3 + 2 * y;
    };
    if (check_image(result, cmp_func)) {
        return 1;
    }

    return 0;
}

int vectorize_2d_with_compute_at() {
    const int width = 35;
    const int height = 17;

    Func f("f"), g("g");
    Var x("x"), y("y");
    f(x, y) = 3 * x + y;
    g(x, y) = f(x, y) + f(x + 1, y);

    Var xi("xi"), xii("xii");
    g.split(x, x, xi, 8, TailStrategy::GuardWithIf)
        .split(xi, xi, xii, 2, TailStrategy::GuardWithIf)
        .vectorize(xi)
        .vectorize(xii);
    f.compute_at(g, xii).vectorize(x);

    Buffer<int> result = g.realize({width, height});

    auto cmp_func = [](int x, int y) {
        return 6 * x + 3 + 2 * y;
    };
    if (check_image(result, cmp_func)) {
        return 1;
    }

    return 0;
}

int vectorize_all_d() {
    const int width = 12;
    const int height = 10;

    Func f("f");
    Var x("x"), y("y"), xi("xi"), yi("yi");

    f(x, y) = 3 * x + y;

    f.compute_root()
        .tile(x, y, x, y, xi, yi, 4, 2, TailStrategy::GuardWithIf)
        .vectorize(x)
        .vectorize(y)
        .vectorize(xi)
        .vectorize(yi);

    f.bound(x, 0, width).bound(y, 0, height);
    Buffer<int> result = f.realize({width, height});

    auto cmp_func = [](int x, int y) {
        return 3 * x + y;
    };
    if (check_image(result, cmp_func)) {
        return 1;
    }

    return 0;
}

int vectorize_lets_order() {
    const int width = 128;
    const int height = 128;

    Var x("x"), y("y"), yo("yo"), yi("yi"), yoi("yoi"), yoio("yoio"), yoii("yoii");
    Func f("f");
    f(x, y) = x + y;
    f.split(y, yo, yi, 8, TailStrategy::Auto)
        .split(yo, yo, yoi, 4, TailStrategy::RoundUp)
        .vectorize(yoi)
        .vectorize(yi)
        .split(yoi, yoio, yoii, 2, TailStrategy::Auto);
    Buffer<int> result = f.realize({width, height});

    auto cmp_func = [](int x, int y) {
        return x + y;
    };
    if (check_image(result, cmp_func)) {
        return 1;
    }

    return 0;
}
int vectorize_inner_of_scalarization() {
    ImageParam in(UInt(8), 2);

    Var x("x_inner"), y("y_inner");

    Func out;
    out(x, y) = in(x, y);

    Var xo("xo"), yo("yo");
    out.split(x, xo, x, 8, TailStrategy::RoundUp)
        .split(y, yo, y, 8, TailStrategy::GuardWithIf)
        .vectorize(x)
        .vectorize(y);

    // The guard on y is around the serial loop over xo, which is around the
    // vectorized loop over x. Neither x nor y should be scalarized.
    class CheckForScalarizedLoop : public Internal::IRMutator {
        using IRMutator::visit;

        Internal::Stmt visit(const Internal::For *op) override {
            if (Internal::ends_with(op->name, ".x_inner")) {
                *x_loop_found = true;
            }

            if (Internal::ends_with(op->name, ".y_inner")) {
                *y_loop_found = true;
            }

            return IRMutator::visit(op);
        }

    public:
        explicit CheckForScalarizedLoop(bool *fx, bool *fy)
            : x_loop_found(fx), y_loop_found(fy) {
        }

        bool *x_loop_found = nullptr;
        bool *y_loop_found = nullptr;
    };

    bool is_x_loop_found = false;
    bool is_y_loop_found = false;

    CheckForScalarizedLoop checker(&is_x_loop_found, &is_y_loop_found);
    out.add_custom_lowering_pass(&checker, nullptr);

    out.compile_jit();

    if (is_x_loop_found) {
        std::cerr << "Found scalarized loop for " << x << "\n";

        return 1;
    }

    if (is_y_loop_found) {
        std::cerr << "Found scalarized loop for " << y << "\n";

        return 1;
    }

    Buffer<uint8_t> input(32, 29);
    input.for_each_element([&](int x, int y) {
        input(x, y) = (uint8_t)(x * 3 + y * 5);
    });
    in.set(input);
    Buffer<uint8_t> result = out.realize({32, 29});
    auto cmp_func = [](int x, int y) {
        return (uint8_t)(x * 3 + y * 5);
    };
    if (check_image(result, cmp_func)) {
        return 1;
    }

    return 0;
}

int vectorize_2d_guard_with_if_on_outer_loop() {
    // Guarding the outer vectorized loop puts a vector condition around the
    // inner vectorized loop. That should become a predicate on the 2D vector
    // store, not serialize the outer loop.
    const int width = 32;
    const int height = 24;

    Func f("f"), g("guarded_producer");
    Var x("x"), y("y"), xi("xi"), yi("yi");

    g(x, y) = 3 * x + y;
    f(x, y) = g(x, y) + g(x + 1, y);

    f.compute_root()
        .tile(x, y, xi, yi, 8, 4, TailStrategy::RoundUp);
    g.compute_at(f, x)
        .vectorize(x, 16, TailStrategy::GuardWithIf)
        .vectorize(y, 8, TailStrategy::GuardWithIf);

    class CheckForScalarizedLoop : public Internal::IRMutator {
        using IRMutator::visit;

        Internal::Stmt visit(const Internal::For *op) override {
            if (Internal::starts_with(op->name, "guarded_producer")) {
                *found = true;
            }
            return IRMutator::visit(op);
        }

    public:
        explicit CheckForScalarizedLoop(bool *f)
            : found(f) {
        }

        bool *found;
    };

    bool scalarized_loop_found = false;
    CheckForScalarizedLoop checker(&scalarized_loop_found);
    f.add_custom_lowering_pass(&checker, nullptr);

    Buffer<int> result = f.realize({width, height});

    if (scalarized_loop_found) {
        printf("Found scalarized loop for guarded_producer\n");
        return 1;
    }

    auto cmp_func = [](int x, int y) {
        return 6 * x + 2 * y + 3;
    };
    if (check_image(result, cmp_func)) {
        return 1;
    }

    return 0;
}

int vectorize_scalar_store_under_vector_if() {
    // The store doesn't depend on the vectorized variable, so under the
    // vector condition it should happen once if any lane is true.
    Func f("f");
    Var x("x");
    RVar ryo("ryo"), ryi("ryi");
    Param<int> p;

    RDom r(0, 4, 0, 32);
    r.where(r.y * r.y > p);

    f(x) = 0;
    f(r.x) = 7;
    f.update()
        .allow_race_conditions()
        .split(r.y, ryo, ryi, 16)
        .vectorize(ryi);

    class CheckForScalarizedLoop : public Internal::IRMutator {
        using IRMutator::visit;

        Internal::Stmt visit(const Internal::For *op) override {
            if (Internal::ends_with(op->name, ".ryi")) {
                *found = true;
            }
            return IRMutator::visit(op);
        }

    public:
        explicit CheckForScalarizedLoop(bool *f)
            : found(f) {
        }

        bool *found;
    };

    bool scalarized_loop_found = false;
    CheckForScalarizedLoop checker(&scalarized_loop_found);
    f.add_custom_lowering_pass(&checker, nullptr);
    f.compile_jit();

    if (scalarized_loop_found) {
        printf("Found scalarized loop for ryi\n");
        return 1;
    }

    // Some lanes are true, then none are.
    for (int threshold : {300, 10000}) {
        p.set(threshold);
        Buffer<int> result = f.realize({4});
        const int expected = threshold < 31 * 31 ? 7 : 0;
        for (int i = 0; i < 4; i++) {
            if (result(i) != expected) {
                printf("result(%d) = %d instead of %d for threshold %d\n",
                       i, result(i), expected, threshold);
                return 1;
            }
        }
    }

    return 0;
}

int main(int argc, char **argv) {
    if (vectorize_2d_round_up()) {
        printf("vectorize_2d_round_up failed\n");
        return 1;
    }

    if (vectorize_2d_guard_with_if_and_predicate()) {
        printf("vectorize_2d_guard_with_if failed\n");
        return 1;
    }

    if (vectorize_2d_inlined_with_update()) {
        printf("vectorize_2d_inlined_with_update failed\n");
        return 1;
    }

    if (vectorize_2d_with_inner_for()) {
        printf("vectorize_2d_with_inner_for failed\n");
        return 1;
    }

    if (vectorize_2d_with_compute_at()) {
        printf("vectorize_2d_with_compute_at failed\n");
        return 1;
    }

    if (vectorize_2d_with_compute_at_vectorized()) {
        printf("vectorize_2d_with_compute_at_vectorized failed\n");
        return 1;
    }

    if (vectorize_all_d()) {
        printf("vectorize_all_d failed\n");
        return 1;
    }

    if (vectorize_lets_order()) {
        printf("vectorize_lets_order failed\n");
        return 1;
    }

    if (vectorize_inner_of_scalarization()) {
        printf("vectorize_inner_of_scalarization failed\n");
        return 1;
    }

    if (vectorize_2d_guard_with_if_on_outer_loop()) {
        printf("vectorize_2d_guard_with_if_on_outer_loop failed\n");
        return 1;
    }

    if (vectorize_scalar_store_under_vector_if()) {
        printf("vectorize_scalar_store_under_vector_if failed\n");
        return 1;
    }

    printf("Success!\n");
    return 0;
}
