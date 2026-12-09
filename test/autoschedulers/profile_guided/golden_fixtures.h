#ifndef PGAS_GOLDEN_FIXTURES_H
#define PGAS_GOLDEN_FIXTURES_H

// Deterministic pipelines shared by the PGAS golden snapshot test and the emitted-schedule
// round-trip test. Every Func, RDom, Var, and ImageParam is explicitly named: auto-generated
// `$N` names depend on construction order and would make snapshots unstable.

#include "Halide.h"

#include <functional>
#include <string>
#include <vector>

namespace pgas_golden {

using namespace Halide;

struct Fixture {
    std::string name;
    std::function<Pipeline()> build;
};

inline Pipeline stencil_chain() {
    Var x("x"), y("y"), c("c");
    ImageParam in(Float(32), 3, "sc_in");
    in.set_estimates({{0, 512}, {0, 512}, {0, 3}});
    Func clamped("sc_clamped"), blur_x("sc_blur_x"), blur_y("sc_blur_y"), sharpen("sc_sharpen"), out("sc_out");
    clamped(x, y, c) = in(clamp(x, 0, 511), clamp(y, 0, 511), c);
    blur_x(x, y, c) = 0.25f * (clamped(x - 1, y, c) + 2.0f * clamped(x, y, c) + clamped(x + 1, y, c));
    blur_y(x, y, c) = 0.25f * (blur_x(x, y - 1, c) + 2.0f * blur_x(x, y, c) + blur_x(x, y + 1, c));
    sharpen(x, y, c) = clamp(2.0f * clamped(x, y, c) - blur_y(x, y, c), 0.0f, 1.0f);
    out(x, y, c) = sharpen(x, y, c);
    out.set_estimates({{0, 512}, {0, 512}, {0, 3}});
    return Pipeline(out);
}

// Multi-octave Gaussian/Laplacian-style pyramid: separable [1 3 3 1] downsampling followed by
// nearest/linear upsampling back to full resolution.
inline Pipeline pyramid() {
    constexpr int levels = 4;
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "pyr_in");
    in.set_estimates({{0, 1024}, {0, 1024}});
    std::vector<Func> down(levels);
    down[0] = Func("pyr_level_0");
    down[0](x, y) = in(clamp(x, 0, 1023), clamp(y, 0, 1023));
    for (int k = 1; k < levels; ++k) {
        Func dx("pyr_dx_" + std::to_string(k)), dy("pyr_level_" + std::to_string(k));
        const Func &prev = down[k - 1];
        dx(x, y) = (prev(2 * x - 1, y) + 3.0f * prev(2 * x, y) + 3.0f * prev(2 * x + 1, y) + prev(2 * x + 2, y)) / 8.0f;
        dy(x, y) = (dx(x, 2 * y - 1) + 3.0f * dx(x, 2 * y) + 3.0f * dx(x, 2 * y + 1) + dx(x, 2 * y + 2)) / 8.0f;
        down[k] = dy;
    }
    Func up = down[levels - 1];
    for (int k = levels - 2; k >= 0; --k) {
        Func ux("pyr_ux_" + std::to_string(k)), uy("pyr_uy_" + std::to_string(k)), r("pyr_recon_" + std::to_string(k));
        ux(x, y) = 0.5f * (up(x / 2, y) + up((x + 1) / 2, y));
        uy(x, y) = 0.5f * (ux(x, y / 2) + ux(x, (y + 1) / 2));
        r(x, y) = down[k](x, y) * 0.5f + uy(x, y) * 0.5f;
        up = r;
    }
    Func out("pyr_out");
    out(x, y) = up(x, y);
    out.set_estimates({{0, 1024}, {0, 1024}});
    return Pipeline(out);
}

// Histogram scatter + prefix-sum scan + data-dependent gather (histogram equalization).
inline Pipeline histogram_equalize() {
    Var x("x"), i("i");
    Var y("y");
    ImageParam in(UInt(8), 2, "he_in");
    in.set_estimates({{0, 512}, {0, 512}});
    RDom r(0, 512, 0, 512, "he_r");
    Func hist("he_hist"), cdf("he_cdf"), out("he_out");
    hist(i) = 0;
    hist(cast<int>(in(r.x, r.y))) += 1;
    cdf(i) = hist(i);
    RDom ri(1, 255, "he_ri");
    cdf(ri) = cdf(ri - 1) + hist(ri);
    out(x, y) = cast<uint8_t>(clamp(cdf(cast<int>(in(x, y))) * 255 / (512 * 512), 0, 255));
    out.set_estimates({{0, 512}, {0, 512}});
    return Pipeline(out);
}

// First-order IIR along y, transpose, IIR again (mirrors apps/iir_blur).
inline Pipeline iir_blur() {
    Var x("x"), y("y"), c("c");
    ImageParam in(Float(32), 3, "iir_in");
    in.set_estimates({{0, 512}, {0, 512}, {0, 3}});
    const float a = 0.25f;
    auto blur_cols = [&](const Func &src, const std::string &prefix) {
        Func blur(prefix + "_blur");
        blur(x, y, c) = src(x, y, c);
        RDom ry(1, 511, prefix + "_ry");
        blur(x, ry, c) = (1.0f - a) * blur(x, ry - 1, c) + a * src(x, ry, c);
        return blur;
    };
    Func src("iir_src");
    src(x, y, c) = in(x, y, c);
    Func b1 = blur_cols(src, "iir_p1");
    Func t1("iir_transpose_1");
    t1(x, y, c) = b1(y, x, c);
    Func b2 = blur_cols(t1, "iir_p2");
    Func out("iir_out");
    out(x, y, c) = b2(y, x, c);
    out.set_estimates({{0, 512}, {0, 512}, {0, 3}});
    return Pipeline(out);
}

// Tuple-valued intermediate and output.
inline Pipeline tuple_minmax() {
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "tm_in");
    in.set_estimates({{0, 512}, {0, 512}});
    Func clamped("tm_clamped"), stats("tm_stats"), out("tm_out");
    clamped(x, y) = in(clamp(x, 0, 511), clamp(y, 0, 511));
    Expr lo = min(min(clamped(x - 1, y), clamped(x, y)), min(clamped(x + 1, y), min(clamped(x, y - 1), clamped(x, y + 1))));
    Expr hi = max(max(clamped(x - 1, y), clamped(x, y)), max(clamped(x + 1, y), max(clamped(x, y - 1), clamped(x, y + 1))));
    stats(x, y) = Tuple(lo, hi);
    out(x, y) = Tuple(stats(x, y)[0], stats(x, y)[1] - stats(x, y)[0]);
    out.set_estimates({{0, 512}, {0, 512}});
    return Pipeline(out);
}

inline Pipeline gemm_f32() {
    Var x("x"), y("y");
    ImageParam A(Float(32), 2, "gemm_A"), B(Float(32), 2, "gemm_B");
    A.set_estimates({{0, 512}, {0, 512}});
    B.set_estimates({{0, 512}, {0, 512}});
    RDom rk(0, 512, "gemm_rk");
    Func prod("gemm_prod"), out("gemm_out");
    prod(x, y) = 0.0f;
    prod(x, y) += A(rk, y) * B(x, rk);
    out(x, y) = prod(x, y);
    out.set_estimates({{0, 512}, {0, 512}});
    return Pipeline(out);
}

// fp16 x fp16 -> fp32 GEMM with constant extents (CUDA WMMA / Metal simdgroup_matrix paths).
inline Pipeline gemm_f16() {
    Var x("x"), y("y");
    ImageParam A(Float(16), 2, "hgemm_A"), B(Float(16), 2, "hgemm_B");
    A.set_estimates({{0, 64}, {0, 64}});
    B.set_estimates({{0, 64}, {0, 64}});
    RDom rk(0, 64, "hgemm_rk");
    Func prod("hgemm_prod"), out("hgemm_out");
    prod(x, y) = 0.0f;
    prod(x, y) += cast<float>(A(rk, y)) * cast<float>(B(x, rk));
    out(x, y) = prod(x, y);
    out.bound(x, 0, 64).bound(y, 0, 64);
    out.set_estimates({{0, 64}, {0, 64}});
    return Pipeline(out);
}

// int8 x int8 -> int32 GEMM with a staged B operand (Intel AMX / ARM dot-product paths).
inline Pipeline gemm_i8() {
    Var x("x"), y("y");
    ImageParam A(Int(8), 2, "igemm_A"), B(Int(8), 2, "igemm_B");
    A.set_estimates({{0, 64}, {0, 64}});
    B.set_estimates({{0, 64}, {0, 64}});
    RDom rk(0, 64, "igemm_rk");
    Func Bf("igemm_Bf"), prod("igemm_prod"), out("igemm_out");
    Bf(x, y) = B(x, y);
    prod(x, y) = 0;
    prod(x, y) += cast<int32_t>(A(rk, y)) * cast<int32_t>(Bf(x, rk));
    out(x, y) = prod(x, y);
    out.bound(x, 0, 64).bound(y, 0, 64);
    out.set_estimates({{0, 64}, {0, 64}});
    return Pipeline(out);
}

// 3x3 convolution layer + ReLU (channel-first layout as in apps/conv_layer).
inline Pipeline conv_layer() {
    constexpr int CI = 32, CO = 32, W = 64, H = 64, N = 4;
    Var co("co"), x("x"), y("y"), n("n");
    ImageParam input(Float(32), 4, "conv_input"), filter(Float(32), 4, "conv_filter");
    ImageParam bias(Float(32), 1, "conv_bias");
    input.set_estimates({{0, CI}, {0, W + 2}, {0, H + 2}, {0, N}});
    filter.set_estimates({{0, CO}, {0, 3}, {0, 3}, {0, CI}});
    bias.set_estimates({{0, CO}});
    RDom r(0, CI, 0, 3, 0, 3, "conv_r");
    Func conv("conv_conv"), relu("conv_relu");
    conv(co, x, y, n) = bias(co);
    conv(co, x, y, n) += filter(co, r.y, r.z, r.x) * input(r.x, x + r.y, y + r.z, n);
    relu(co, x, y, n) = max(0.0f, conv(co, x, y, n));
    relu.set_estimates({{0, CO}, {0, W}, {0, H}, {0, N}});
    return Pipeline(relu);
}

// 5x5 patch-sum reduction feeding a whole-image scalar reduction (rfactor candidate).
inline Pipeline patch_reduce() {
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "pr_in");
    in.set_estimates({{0, 512}, {0, 512}});
    Func clamped("pr_clamped"), box("pr_box"), norm("pr_norm"), total("pr_total"), out("pr_out");
    clamped(x, y) = in(clamp(x, 0, 511), clamp(y, 0, 511));
    RDom rp(-2, 5, -2, 5, "pr_rp");
    box(x, y) = 0.0f;
    box(x, y) += clamped(x + rp.x, y + rp.y);
    norm(x, y) = box(x, y) / 25.0f;
    RDom ra(0, 512, 0, 512, "pr_ra");
    total() = 0.0f;
    total() += norm(ra.x, ra.y);
    out(x, y) = norm(x, y) - total() / (512.0f * 512.0f);
    out.set_estimates({{0, 512}, {0, 512}});
    return Pipeline(out);
}

// 2x box downsample followed by phase-dependent linear upsample (rational Jacobians).
inline Pipeline resample() {
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "rs_in");
    in.set_estimates({{0, 1024}, {0, 1024}});
    Func clamped("rs_clamped"), down("rs_down"), up_x("rs_up_x"), up_y("rs_up_y"), out("rs_out");
    clamped(x, y) = in(clamp(x, 0, 1023), clamp(y, 0, 1023));
    down(x, y) = 0.25f * (clamped(2 * x, 2 * y) + clamped(2 * x + 1, 2 * y) +
                          clamped(2 * x, 2 * y + 1) + clamped(2 * x + 1, 2 * y + 1));
    up_x(x, y) = select(x % 2 == 0, down(x / 2, y), 0.5f * (down(x / 2, y) + down(x / 2 + 1, y)));
    up_y(x, y) = select(y % 2 == 0, up_x(x, y / 2), 0.5f * (up_x(x, y / 2) + up_x(x, y / 2 + 1)));
    out(x, y) = clamped(x, y) - up_y(x, y);
    out.set_estimates({{0, 1024}, {0, 1024}});
    return Pipeline(out);
}

// Per-row histogram whose input is also consumed pointwise by the output (SplitCone /
// gather-split-cone paths).
inline Pipeline row_histogram() {
    Var x("x"), y("y");
    ImageParam in(UInt(8), 3, "rh_in");
    in.set_estimates({{0, 256}, {0, 256}, {0, 3}});
    RDom r(0, 256, "rh_r");
    Func luma("rh_luma"), hrows("rh_hrows"), out("rh_out");
    luma(x, y) = cast<int32_t>(in(clamp(x, 0, 255), clamp(y, 0, 255), 0));
    hrows(x, y) = 0;
    hrows(clamp(luma(r, y), 0, 255), y) += 1;
    out(x, y) = luma(x, y) + hrows(clamp(x, 0, 255), y);
    out.set_estimates({{0, 256}, {0, 256}});
    return Pipeline(out);
}

// Small sibling branches sharing one producer (sibling fusion / compute_with paths).
inline Pipeline sibling_branches() {
    Var x("x"), y("y");
    ImageParam in(Float(32), 2, "sib_in");
    in.set_estimates({{0, 512}, {0, 512}});
    Func src("sib_src"), gx("sib_gx"), gy("sib_gy"), mag("sib_mag");
    src(x, y) = in(clamp(x, 0, 511), clamp(y, 0, 511));
    gx(x, y) = src(x + 1, y) - src(x - 1, y);
    gy(x, y) = src(x, y + 1) - src(x, y - 1);
    mag(x, y) = sqrt(gx(x, y) * gx(x, y) + gy(x, y) * gy(x, y));
    mag.set_estimates({{0, 512}, {0, 512}});
    return Pipeline(mag);
}

inline const std::vector<Fixture> &all_fixtures() {
    static const std::vector<Fixture> fixtures = {
        {"stencil_chain", stencil_chain},
        {"pyramid", pyramid},
        {"histogram_equalize", histogram_equalize},
        {"iir_blur", iir_blur},
        {"tuple_minmax", tuple_minmax},
        {"gemm_f32", gemm_f32},
        {"gemm_f16", gemm_f16},
        {"gemm_i8", gemm_i8},
        {"conv_layer", conv_layer},
        {"patch_reduce", patch_reduce},
        {"resample", resample},
        {"row_histogram", row_histogram},
        {"sibling_branches", sibling_branches},
    };
    return fixtures;
}

struct GoldenTarget {
    std::string tag;         // Stable file-name tag
    std::string target;      // Fixed Target string (never the host)
    std::string hw_profile;  // HardwareProfile JSON file name
    bool in_targets_dir;     // true: src/.../targets/, false: test golden/hw/
};

inline const std::vector<GoldenTarget> &all_targets() {
    static const std::vector<GoldenTarget> targets = {
        {"arm64_osx_sme2", "arm-64-macos-arm_dot_prod-arm_fp16-sme2-sme_svl512", "apple_m5_max.json", true},
        {"arm64_osx_metal", "arm-64-macos-arm_dot_prod-arm_fp16-metal", "apple_m5_max_metal.json", true},
        {"x86_64_linux_avx2", "x86-64-linux-avx2-fma-f16c-sse41", "x86_64_linux_avx2.json", false},
        {"x86_64_linux_spr", "x86-64-linux-avx512_sapphirerapids", "x86_64_linux_spr.json", false},
        {"cuda_sm80", "x86-64-linux-cuda-cuda_capability_80", "cuda_sm80.json", false},
    };
    return targets;
}

}  // namespace pgas_golden

#endif  // PGAS_GOLDEN_FIXTURES_H
