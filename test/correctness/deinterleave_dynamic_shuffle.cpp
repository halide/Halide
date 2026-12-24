#include "Halide.h"

using namespace Halide;
using namespace Halide::Internal;

int main(int argc, char **argv) {
    // A dynamic_shuffle's lookup table has its own lane count, unrelated to
    // the result's. Deinterleaving must only touch the indices.
    std::vector<Expr> entries;
    for (int i = 0; i < 16; i++) {
        entries.push_back(cast<int8_t>(i * 7 - 50));
    }
    Expr table = Shuffle::make_concat(entries);
    Expr idx = Variable::make(UInt(8, 32), "idx");
    Expr e = Call::make(Int(8, 32), Call::dynamic_shuffle, {table, idx, 0, 15}, Call::PureIntrinsic);

    for (int odd = 0; odd < 2; odd++) {
        Expr got = odd ? extract_odd_lanes(e) : extract_even_lanes(e);
        Expr idx_part = odd ? extract_odd_lanes(idx) : extract_even_lanes(idx);
        Expr want = Call::make(Int(8, 16), Call::dynamic_shuffle, {table, idx_part, 0, 15}, Call::PureIntrinsic);
        if (!equal(got, want)) {
            internal_error << got << " != " << want << "\n";
        }
    }

    // Extracting a single lane from dynamic_shuffle must NOT produce an
    // invalid scalar dynamic_shuffle; it should wrap in a scalar extract.
    {
        Expr got = extract_lane(e, 3);
        Expr want = Shuffle::make_extract_element(e, 3);
        if (!equal(got, want)) {
            internal_error << "extract_lane(dynamic_shuffle, 3): " << got << " != " << want << "\n";
        }
    }

    // Non-lanewise intrinsics whose arguments have the same lane count as the
    // return type (or are all scalars) must also wrap in Shuffle::make_slice
    // rather than deinterleaving their arguments.
    {
        Expr lane = Variable::make(Int(32), "lane");
        Expr a = Variable::make(Int(32, 8), "a");
        Expr b = Variable::make(Int(32, 8), "b");
        Expr c = Variable::make(Int(32, 8), "c");

        Expr mma = Call::make(Int(32, 8), Call::wmma_mma,
                              {16, 16, 16, 0, 0, a, b, c, lane}, Call::Intrinsic);
        if (!equal(extract_even_lanes(mma), Shuffle::make_slice(mma, 0, 2, 4))) {
            internal_error << "wmma_mma was wrongly deinterleaved: " << extract_even_lanes(mma) << "\n";
        }

        Expr owns = Call::make(UInt(1, 256), Call::wmma_lane_owns,
                               {16, 16, 16, lane}, Call::Intrinsic);
        if (!equal(extract_even_lanes(owns), Shuffle::make_slice(owns, 0, 2, 128))) {
            internal_error << "wmma_lane_owns was wrongly deinterleaved: " << extract_even_lanes(owns) << "\n";
        }

        Expr bypass = Call::make(Int(32, 8), Call::cuda_bypass_registers,
                                 {a, 0, StringImm::make("f")}, Call::Intrinsic);
        if (!equal(extract_even_lanes(bypass), Shuffle::make_slice(bypass, 0, 2, 4))) {
            internal_error << "cuda_bypass_registers was wrongly deinterleaved: " << extract_even_lanes(bypass) << "\n";
        }

        Expr tile_load = Call::make(Int(8, 256), "tile_load", {0, 0}, Call::Intrinsic);
        if (!equal(extract_even_lanes(tile_load), Shuffle::make_slice(tile_load, 0, 2, 128))) {
            internal_error << "unregistered tile_load was wrongly deinterleaved: "
                           << extract_even_lanes(tile_load) << "\n";
        }

        // Meanwhile, genuinely lanewise intrinsics still push deinterleaving
        // through to their arguments.
        Expr abs_a = Call::make(UInt(32, 8), Call::abs, {a}, Call::PureIntrinsic);
        Expr want_abs = Call::make(UInt(32, 4), Call::abs, {extract_even_lanes(a)}, Call::PureIntrinsic);
        if (!equal(extract_even_lanes(abs_a), want_abs)) {
            internal_error << "lanewise abs was not deinterleaved: " << extract_even_lanes(abs_a) << "\n";
        }
    }

    // Direct Call::is_lanewise() classification checks.
    {
        Expr v4 = Variable::make(Int(32, 4), "v4");
        Expr f4 = Variable::make(Float(32, 4), "f4");
        Expr x = Variable::make(Int(32), "x");
        auto check_lanewise = [](const Expr &call_expr, bool expected, const char *label) {
            const Call *c = call_expr.as<Call>();
            internal_assert(c != nullptr);
            if (c->is_lanewise() != expected) {
                internal_error << "Call::is_lanewise() mismatch for " << label
                               << ": got " << c->is_lanewise() << ", expected " << expected << "\n";
            }
        };

        check_lanewise(Call::make(UInt(32, 4), Call::abs, {v4}, Call::PureIntrinsic), true, "abs");
        check_lanewise(Call::make(Int(32, 4), Call::if_then_else, {v4 > 0, v4, v4}, Call::Intrinsic), true, "if_then_else");
        check_lanewise(Call::make(Int(32, 4), Call::require, {v4 > 0, v4, StringImm::make("err")}, Call::Intrinsic), true, "require");
        check_lanewise(Call::make(Handle().with_lanes(4), Call::make_struct, {v4, x}, Call::Intrinsic), true, "vector make_struct");
        check_lanewise(Call::make(Handle(), Call::make_struct, {v4, x}, Call::Intrinsic), false, "scalar make_struct with vector arg");
        check_lanewise(Call::make(Float(32, 4), "sin_f32", {f4}, Call::PureExtern), true, "sin_f32 PureExtern");
        check_lanewise(Call::make(Int(32), "dp4a", {v4, v4, x}, Call::PureExtern), false, "dp4a PureExtern");
        check_lanewise(Call::make(UInt(8, 128), "halide.hexagon.interleave.vb", {Variable::make(UInt(8, 128), "hv")}, Call::PureExtern), false, "hexagon interleave PureExtern");
        check_lanewise(e, false, "dynamic_shuffle");
        check_lanewise(Call::make(Int(32, 4), Call::bundle, {v4}, Call::PureIntrinsic), false, "bundle");
        check_lanewise(Call::make(Int(32), Call::gpu_shuffle_down, {x, 1, 32}, Call::Intrinsic), false, "gpu_shuffle_down");
        check_lanewise(Call::make(Int(32), Call::get_runtime_vscale, {}, Call::PureIntrinsic), true, "get_runtime_vscale");
        check_lanewise(Call::make(Int(32), Call::declare_box_touched, {StringImm::make("f"), x, x}, Call::Intrinsic), true, "declare_box_touched");
        check_lanewise(Call::make(Float(32), Call::random, {x}, Call::PureIntrinsic), true, "random");
    }

    // Simplify's broadcast lifting must not lift broadcasts out of non-lanewise
    // pure calls (which would manufacture invalid scalar calls).
    {
        Expr b_table = Broadcast::make(cast<int8_t>(5), 16);
        Expr b_idx = Broadcast::make(cast<uint8_t>(0), 16);
        Expr b_ds = Call::make(Int(8, 16), Call::dynamic_shuffle, {b_table, b_idx, 0, 15}, Call::PureIntrinsic);
        Expr simp_ds = simplify(b_ds);
        if (simp_ds.as<Broadcast>() != nullptr) {
            internal_error << "simplify lifted broadcast out of dynamic_shuffle: " << simp_ds << "\n";
        }

        Expr b_hvx = Call::make(UInt(8, 128), "halide.hexagon.interleave.vb",
                                {Broadcast::make(cast<uint8_t>(7), 128)}, Call::PureExtern);
        Expr simp_hvx = simplify(b_hvx);
        if (simp_hvx.as<Broadcast>() != nullptr) {
            internal_error << "simplify lifted broadcast out of hexagon interleave: " << simp_hvx << "\n";
        }

        // Lanewise PureExtern calls still lift broadcasts.
        Expr fx = Variable::make(Float(32), "fx");
        Expr b_ext = Call::make(Float(32, 4), "fast_inverse_f32", {Broadcast::make(fx, 4)}, Call::PureExtern);
        Expr want_ext = Broadcast::make(Call::make(Float(32), "fast_inverse_f32", {fx}, Call::PureExtern), 4);
        if (!equal(simplify(b_ext), want_ext)) {
            internal_error << "simplify failed to lift broadcast out of lanewise PureExtern: "
                           << simplify(b_ext) << "\n";
        }
    }

    // Bounds inference must not construct scalar calls for non-lanewise vector
    // pure calls, while still bounding dynamic_shuffle by its table and keeping
    // scalar pure intrinsics single-point.
    {
        Scope<Interval> empty_scope;
        Expr b_table = Broadcast::make(cast<int8_t>(5), 16);
        Expr b_idx = Broadcast::make(cast<uint8_t>(0), 16);
        Expr b_ds = Call::make(Int(8, 16), Call::dynamic_shuffle, {b_table, b_idx, 0, 15}, Call::PureIntrinsic);
        Interval ds_bounds = bounds_of_expr_in_scope(b_ds, empty_scope);
        if (!ds_bounds.is_single_point() || !equal(ds_bounds.min, cast<int8_t>(5))) {
            internal_error << "unexpected bounds for broadcast dynamic_shuffle: "
                           << ds_bounds.min << " .. " << ds_bounds.max << "\n";
        }

        Expr b_hvx = Call::make(UInt(8, 128), "halide.hexagon.interleave.vb",
                                {Broadcast::make(cast<uint8_t>(7), 128)}, Call::PureExtern);
        Interval hvx_bounds = bounds_of_expr_in_scope(b_hvx, empty_scope);
        if (hvx_bounds.is_single_point() ||
            !equal(hvx_bounds.min, UInt(8).min()) ||
            !equal(hvx_bounds.max, UInt(8).max())) {
            internal_error << "expected type bounds [0, 255] for hexagon interleave, got: "
                           << hvx_bounds.min << " .. " << hvx_bounds.max << "\n";
        }

        Expr vscale = Call::make(Int(32), Call::get_runtime_vscale, {}, Call::PureIntrinsic);
        Interval vs_bounds = bounds_of_expr_in_scope(vscale, empty_scope);
        if (!vs_bounds.is_single_point() || !equal(vs_bounds.min, vscale)) {
            internal_error << "scalar get_runtime_vscale lost single-point bound\n";
        }
    }

    printf("Success!\n");
    return 0;
}
