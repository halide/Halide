#include "Halide.h"
#include "expect_user_error.h"

#include <cstdio>

using namespace Halide;

int main(int argc, char **argv) {
    Var x("x"), y("y");

    // Estimates can describe intermediate Funcs. An output can constrain its
    // buffer independently of a clone used by another output.
    {
        Func intermediate, result, consumer;
        intermediate(x) = x;
        result(x) = intermediate(x) + 1;
        consumer(x) = result(x) + 1;
        intermediate.compute_root().align_storage(x, 16);
        intermediate.output_buffer().dim(0).set_estimate(0, 16);
        intermediate.output_buffer().dim(0).set_stride(2).set_stride(Expr());
        result.output_buffer().dim(0).set_extent(16);
        Func clone = result.clone_in(consumer);
        Pipeline({consumer, result}).compile_to_module({}, "two_outputs");
        clone.output_buffer().dim(0).set_extent(4);
        clone.realize({4});
        result.realize({16});
    }

    if (!exceptions_enabled()) {
        printf("[SKIP] Checking diagnostics requires exceptions.\n");
        return 0;
    }

    int failures = 0;
    auto check_output = [&](const char *directive, auto schedule) {
        Func f("output");
        f(x, y) = x + y;
        schedule(f);
        failures += !expect_user_error(directive, directive, [&] { f.compile_to_module({}); });
    };
    check_output("align_storage", [&](Func &f) { f.align_storage(x, 16); });
    check_output("bound_storage", [&](Func &f) { f.bound_storage(x, 16); });
    check_output("fold_storage", [&](Func &f) { f.fold_storage(y, 4); });
    check_output("reorder_storage", [&](Func &f) { f.reorder_storage(y, x); });
    check_output("reorder_storage", [&](Func &f) { f.reorder_storage(x, y); });
    check_output("ring_buffer", [](Func &f) { f.ring_buffer(2); });
    check_output("store_in", [](Func &f) { f.store_in(MemoryType::Stack); });

    // Converting a wrapper to a copy must preserve its storage schedule.
    {
        ImageParam input(Int(32), 1);
        Func f;
        f(x) = input(x);
        f.align_storage(x, 16).copy_to_host();
        failures += !expect_user_error("copy_alignment", "align_storage", [&] { f.compile_to_module({input}); });
    }
    {
        ImageParam input(Int(32), 1);
        Func f;
        f(x) = input(x);
        f.split_storage(x, Var("xo"), Var("xi"), 4);
        failures += !expect_user_error("copy_split", "split_storage", [&] { f.copy_to_host(); });
    }
    {
        ImageParam input(Int(32), 1);
        Func f, consumer;
        f(x) = input(x);
        consumer(x) = f(x) + 1;
        Func clone = f.clone_in(consumer);
        clone.output_buffer().dim(0).set_extent(16);
        clone.copy_to_host().compute_root();
        failures += !expect_user_error("clone_copy_extent", "extent of dimension 0", [&] {
            consumer.compile_to_module({input});
        });
    }

    auto check_intermediate = [&](const char *constraint, int tuple_index, auto constrain) {
        Func f("producer"), g("consumer");
        f(x, y) = Tuple(x + y, x - y);
        g(x, y) = f(x, y)[0] + f(x, y)[1];
        constrain(f.output_buffers()[tuple_index]);
        failures += !expect_user_error(constraint, "is not a pipeline output", [&] { g.compile_to_module({}); });
    };
    check_intermediate("min", 0, [](OutputImageParam p) { p.dim(1).set_min(0); });
    check_intermediate("extent", 0, [](OutputImageParam p) { p.dim(0).set_extent(16); });
    check_intermediate("stride", 1, [](OutputImageParam p) { p.dim(0).set_stride(2); });
    check_intermediate("explicit_unit_stride", 1, [](OutputImageParam p) { p.dim(0).set_stride(1); });
    check_intermediate("host_alignment", 1, [](OutputImageParam p) { p.set_host_alignment(32); });
    check_intermediate("memory_type", 0, [](OutputImageParam p) { p.store_in(MemoryType::GPUTexture); });

    // A typed Func can acquire constraints before its extern definition.
    {
        Func f(Int(32), 1, "extern_producer"), g("consumer");
        f.output_buffer().dim(0).set_extent(16);
        f.define_extern("extern_stage", {}, Int(32), {x});
        f.compute_root();
        g(x) = f(x);
        failures += !expect_user_error("extern_extent", "is not a pipeline output", [&] { g.compile_to_module({}); });
    }

    if (failures) {
        return 1;
    }
    printf("Success!\n");
    return 0;
}
