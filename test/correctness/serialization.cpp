#include "Halide.h"
#include <cstdio>

using namespace Halide;

#ifdef TEST_WITH_SERIALIZATION

#include "expect_user_error.h"

#include <map>
#include <vector>

namespace {

// A pipeline whose Expr tree nests deeper than flatbuffers::Verifier's
// default max_depth (64), to make sure legitimate pipelines aren't rejected
// by the verifier that guards deserialize().
Pipeline make_deeply_nested_pipeline(Var x, Var y) {
    Expr e = x + y;
    for (int i = 0; i < 300; i++) {
        e = e + i * (x - y);
    }
    Func f("deeply_nested");
    f(x, y) = e;
    return Pipeline(f);
}

}  // namespace

int main() {
    Var x("x"), y("y");

    // A pipeline nested well past the verifier's default table-depth limit
    // round-trips through serialize/deserialize without error.
    {
        Pipeline pipeline = make_deeply_nested_pipeline(x, y);

        std::vector<uint8_t> data;
        std::map<std::string, Parameter> params;
        serialize_pipeline(pipeline, data, params);

        Pipeline deserialized = deserialize_pipeline(data, params);
        Buffer<int> result = deserialized.realize({4, 4});

        Buffer<int> expected = pipeline.realize({4, 4});
        for (int j = 0; j < 4; j++) {
            for (int i = 0; i < 4; i++) {
                if (result(i, j) != expected(i, j)) {
                    printf("Mismatch at (%d, %d): expected %d, got %d\n",
                           i, j, expected(i, j), result(i, j));
                    return 1;
                }
            }
        }
    }

    // A prefetch of an ImageParam, which is an external parameter. Skipped on
    // HVX targets, which can't compile host-side prefetches (#9496).
    if (!get_jit_target_from_environment().has_feature(Target::HVX)) {
        ImageParam input(Int(32), 2, "input");
        Func f("f");
        f(x, y) = input(x, y) * 2;
        f.prefetch(input, y, y, 2);

        std::vector<uint8_t> data;
        std::map<std::string, Parameter> params;
        serialize_pipeline(Pipeline(f), data, params);
        Pipeline deserialized = deserialize_pipeline(data, params);

        Buffer<int> in(4, 4);
        in.fill(3);
        input.set(in);
        Buffer<int> result = deserialized.realize({4, 4});
        for (int j = 0; j < 4; j++) {
            for (int i = 0; i < 4; i++) {
                if (result(i, j) != 6) {
                    printf("Mismatch at (%d, %d): expected 6, got %d\n", i, j, result(i, j));
                    return 1;
                }
            }
        }
    }

    // storage_splits survive a round trip.
    {
        Func f("f"), g("g");
        Var xo("xo"), xi("xi");
        f(x, y) = x + y;
        g(x, y) = f(x, y);
        f.compute_root().split_storage(x, xo, xi, 4).reorder_storage(xi, y, xo);

        std::vector<uint8_t> data;
        std::map<std::string, Parameter> params;
        serialize_pipeline(Pipeline(g), data, params);
        Pipeline deserialized = deserialize_pipeline(data, params);

        bool found = false;
        std::map<std::string, Internal::Function> env =
            Internal::find_transitive_calls(deserialized.outputs()[0].function());
        for (const auto &p : env) {
            const auto &splits = p.second.schedule().storage_splits();
            if (p.second.name() == f.name() && splits.size() == 1 &&
                splits[0].old_var == x.name() && splits[0].outer == xo.name() &&
                splits[0].inner == xi.name() && is_const(splits[0].factor, 4)) {
                found = true;
            }
        }
        if (!found) {
            printf("storage_splits were not preserved by serialization\n");
            return 1;
        }

        Buffer<int> result = deserialized.realize({10, 6});
        for (int j = 0; j < 6; j++) {
            for (int i = 0; i < 10; i++) {
                if (result(i, j) != i + j) {
                    printf("Split storage mismatch at (%d, %d): got %d\n", i, j, result(i, j));
                    return 1;
                }
            }
        }
    }

    // Explicit constraints that match the defaults must survive serialization.
    // Which constraint is invalid depends on whether f is an output.
    if (exceptions_enabled()) {
        Func f("f"), g("g");
        f(x, y) = x + y;
        g(x, y) = f(x, y);
        f.reorder_storage(x, y);
        f.output_buffer().dim(0).set_stride(1);

        auto round_trip = [](const Func &output) {
            std::vector<uint8_t> data;
            serialize_pipeline(Pipeline(output), data);
            return deserialize_pipeline(data, {});
        };
        Pipeline output_f = round_trip(f);
        if (!expect_user_error("serialized_storage_order", "reorder_storage", [&] {
                output_f.compile_to_module({}, "output_f");
            })) {
            return 1;
        }
        Pipeline output_g = round_trip(g);
        if (!expect_user_error("serialized_unit_stride", "stride of dimension 0", [&] {
                output_g.compile_to_module({}, "output_g");
            })) {
            return 1;
        }

        // Older files stored the final dimension order without an explicit-order
        // flag. FlatBuffers omits the flag when it has its default value (false).
        Func legacy("legacy");
        legacy(x, y) = x + y;
        legacy.reorder_storage(y, x);
        legacy.function().schedule().storage_order_explicit() = false;
        Pipeline legacy_output = round_trip(legacy);
        if (!expect_user_error("legacy_storage_order", "reorder_storage", [&] {
                legacy_output.compile_to_module({}, "legacy_output");
            })) {
            return 1;
        }
    }

    // A corrupted buffer is still rejected: raising max_depth must not
    // disable the structural verification #9395 added.
    {
        Func f("f");
        f(x, y) = x + y;

        std::vector<uint8_t> data;
        std::map<std::string, Parameter> params;
        serialize_pipeline(Pipeline(f), data, params);

        for (size_t i = data.size() / 2; i < data.size() / 2 + 32 && i < data.size(); i++) {
            data[i] ^= 0xff;
        }

        bool rejected = false;
        try {
            deserialize_pipeline(data, params);
        } catch (const Error &) {
            rejected = true;
        }
        if (!rejected) {
            printf("Deserializing a corrupted buffer should have thrown an error\n");
            return 1;
        }
    }

    printf("Success!\n");
    return 0;
}

#else

int main() {
    printf("[SKIP] Halide was compiled without serialization support.\n");
    return 0;
}

#endif
