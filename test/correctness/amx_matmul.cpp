#include "Halide.h"
#include "halide_test_dirs.h"
#include <stdio.h>

using namespace Halide;

void fill_buffer_a_bf16(Buffer<bfloat16_t> &buf, int row, int acc) {
    for (int iy = 0; iy < row; ++iy) {
        for (int ix = 0; ix < acc; ++ix) {
            // value between 0 and 100
            bfloat16_t val = bfloat16_t(((float)rand() / (float)(RAND_MAX)) * 100.f);
            buf(ix, iy) = val;
        }
    }
}

template<typename IntT>
void fill_buffer_a(Buffer<IntT> &buf, int row, int acc) {
    for (int iy = 0; iy < row; iy++) {
        for (int ix = 0; ix < acc; ix++) {
            buf(ix, iy) = rand() % 256 + std::numeric_limits<IntT>::min();
        }
    }
}

bool equal_eps(float lhs, float rhs, float eps) {
    return std::abs(lhs - rhs) / (std::max(std::abs(lhs), std::abs(rhs)) + 1e-10f) < eps;
}

struct make_uint_t {
    template<typename... Args>
    Type operator()(Args &&...args) const {
        return UInt(static_cast<Args &&>(args)...);
    }
};

struct make_int_t {
    template<typename... Args>
    Type operator()(Args &&...args) const {
        return Int(static_cast<Args &&>(args)...);
    }
};

template<typename T>
void print_mat(const Buffer<T> &buf, int rows, int cols) {
    using cast_T = std::conditional_t<std::is_integral_v<T>, int, T>;
    for (int j = 0; j != rows; ++j) {
        for (int i = 0; i != cols; ++i) {
            std::cout << static_cast<cast_T>(buf(i, j)) << " ";
        }
        std::cout << std::endl;
    }
}

template<typename T>
void print_mat_rhs(const Buffer<T> &buf, int rows, int cols) {
    using cast_T = std::conditional_t<std::is_integral_v<T>, int, T>;
    for (int j = 0; j != (rows / (4 / sizeof(T))); ++j) {
        for (int k = 0; k != (4 / sizeof(T)); ++k) {
            for (int i = 0; i != cols; ++i) {
                std::cout << static_cast<cast_T>(buf(k, i, j)) << " ";
            }

            std::cout << std::endl;
        }
    }
}

template<typename LhsInt8, typename RhsInt8>
bool matmul(int col, int row, int acc, int tile_x, int tile_y, int tile_r, bool use_intrinsic) {
    Buffer<LhsInt8> A_buf(acc, row);
    Buffer<RhsInt8> B_buf(col, acc);  // natural 2D (col, k)

    Var x("x"), y("y");
    RDom r(0, acc);

    // Repack B into VNNI format with split_storage instead of requiring a
    // pre-packed 3D input. Bf wraps the buffer; its storage splits the K axis
    // into runs of four with the run innermost.
    Func Bf(B_buf);

    Func mm("matmul");

    mm(x, y) = 0;

    if (use_intrinsic) {
        mm(x, y) += widening_mul(A_buf(r, y), Bf(x, r));
    } else {
        mm(x, y) += cast<int32_t>(A_buf(r, y)) * cast<int32_t>(Bf(x, r));
    }

    Var rxi("rxi"), ryi("ryi"), xi("xi"), yi("yi");
    RVar rri("rri"), rro("rro");

    // An outer layer of tiling is necessary to reuse repeated subtile
    // loads. But if you go too big you'll run out of tile registers and
    // compilation will fail (The LLVM AMX register allocator will spill, but it
    // seems to be fussy about it). Doing this also tests the case of more than
    // one matrix multiply operation applied to a single tile allocation.
    int outer_tile_x = col > tile_x ? 2 : 1, outer_tile_y = row > tile_y ? 2 : 1;

    // Process the output in panels of columns, with the panel loop outermost
    // and the rows inside it, so the VNNI repack of B can be staged once per
    // panel and reused across all the rows.
    int ncol_tiles = col / (tile_x * outer_tile_x);
    Var xp("xp"), xt("xt");

    mm.compute_at(mm.in(), xt)
        .store_in(MemoryType::Tile)
        .update()
        .tile(x, y, rxi, ryi, tile_x, tile_y, TailStrategy::GuardWithIf)
        .split(r, rro, rri, tile_r)
        .reorder(rri, rxi, ryi, rro, x, y)
        .atomic()
        .vectorize(rri)
        .vectorize(rxi)
        .vectorize(ryi)
        .tile(x, y, xi, yi, outer_tile_x, outer_tile_y)
        .reorder(rri, rxi, ryi, xi, yi, rro, x, y)
        .unroll(xi)
        .unroll(yi);

    Var ixi("ixi"), iyi("iyi");
    mm.compute_at(mm.in(), xt)
        .tile(x, y, ixi, iyi, tile_x, tile_y)
        .vectorize(ixi)
        .vectorize(iyi)
        .unroll(x)
        .unroll(y);

    // schedule the consumer, with a panel loop over columns outermost.
    Var mmxi("mmxi"), mmyi("mmyi");
    mm.in()
        .tile(x, y, mmxi, mmyi, tile_x * outer_tile_x, tile_y * outer_tile_y)
        .vectorize(mmxi, tile_x)
        .vectorize(mmyi, tile_y)
        .unroll(mmxi)
        .unroll(mmyi)
        .split(x, xp, xt, ncol_tiles)
        .reorder(mmxi, mmyi, xt, y, xp);

    // Repack B into VNNI format, staged once per column panel (reused across
    // the rows). It's a 4-way interleave, so vectorize across columns entirely
    // and vectorize the K-run to get vector interleave code.
    Var ko("ko"), ki("ki"), lko("lko"), lki("lki");
    Bf.compute_at(mm.in(), xp)
        .split_storage(_1, ko, ki, 4)
        .reorder_storage(ki, _0, ko)
        .split(_1, lko, lki, 4)
        .reorder(lki, _0, lko)
        .vectorize(lki)
        .vectorize(_0);

    Func result = mm.in();

    fill_buffer_a(A_buf, row, acc);
    fill_buffer_a(B_buf, acc, col);  // a natural 2D (col, k) matrix

    Buffer<int32_t> out(col, row);

    Target target = get_jit_target_from_environment();
    if (target.has_feature(Target::AVX512_SapphireRapids)) {
        result.realize(out);
    } else {
        // Just compile it to see if anything crashes
        result.compile_to_assembly(Internal::get_test_tmp_dir() + "amx_matmul.s",
                                   {A_buf, B_buf}, Target{"x86-64-linux-avx512_sapphirerapids-no_asserts-no_runtime-no_bounds_query"});
        // Tile memory on the host is still AMX when the target also has a GPU.
        result.compile_to_assembly(Internal::get_test_tmp_dir() + "amx_matmul_cuda.s",
                                   {A_buf, B_buf}, Target{"x86-64-linux-avx512_sapphirerapids-cuda-no_asserts-no_runtime-no_bounds_query"});
        return true;
    }

    // uncomment to check the matrices
    // std::cout << "Matrix A\n";
    // print_mat(A_buf, row, acc);
    // std::cout << "Matrix B\n";
    // print_mat_rhs(B_buf, acc, col);

    // std::cout << "result\n";
    // print_mat(out, row, col);

    for (int j = 0; j < row; ++j) {
        for (int i = 0; i < col; ++i) {
            int32_t val = 0;
            for (int k = 0; k < acc; ++k) {
                val += static_cast<int32_t>(A_buf(k, j)) * static_cast<int32_t>(B_buf(i, k));
            }
            if (val != out(i, j)) {
                std::cerr << "Invalid result at " << i << ", " << j << "\n"
                          << out(i, j) << " != " << val << "\n"
                          << "Matrix dims: " << row << "x" << col << "x" << acc << "\nTile dims: " << tile_x << "x" << tile_y << "x" << tile_r << "\n";
                return false;
            }
        }
    }

    return true;
}

bool matmul_bf16(int col, int row, int acc, int tile_x, int tile_y, int tile_r, bool use_intrinsics) {
    Var x("x"), y("y");
    Buffer<bfloat16_t> A(acc, row);
    Buffer<bfloat16_t> B(col, acc);  // natural 2D (col, k)

    RDom r(0, acc, "acc");

    // Repack B into VNNI format with split_storage (K-run of two for bf16).
    Func Bf(B);

    Func mm("matmul");
    mm(x, y) = 0.f;
    if (use_intrinsics) {
        mm(x, y) += widening_mul(A(r.x, y), Bf(x, r.x));
    } else {
        mm(x, y) += cast<float>(A(r.x, y)) * cast<float>(Bf(x, r.x));
    }

    Var rxi("rxi"), ryi("ryi");
    RVar rri("rri"), rro("rro");

    // Panel loop over columns outermost, rows inside, so B's repack is staged
    // once per panel and reused across rows.
    int ncol_tiles = col / tile_x;
    Var xp("xp"), xt("xt");

    mm.compute_at(mm.in(), xt)
        .store_in(MemoryType::Tile)
        .update()
        .tile(x, y, rxi, ryi, tile_x, tile_y, TailStrategy::GuardWithIf)
        .split(r.x, rro, rri, tile_r)
        .reorder({rri, rxi, ryi, rro, x, y})
        .atomic()
        .vectorize(rri)
        .vectorize(rxi)
        .vectorize(ryi);

    Var ixi("ixi"), iyi("iyi");
    mm.compute_at(mm.in(), xt)
        .tile(x, y, ixi, iyi, tile_x, tile_y)
        .vectorize(ixi)
        .vectorize(iyi);

    // schedule the consumer, with a panel loop over columns outermost.
    Var mmxi("mmxi"), mmyi("mmyi");
    mm.in()
        .tile(x, y, mmxi, mmyi, tile_x, tile_y)
        .vectorize(mmxi)
        .vectorize(mmyi)
        .split(x, xp, xt, ncol_tiles)
        .reorder(mmxi, mmyi, xt, y, xp);

    // Repack B into VNNI format, staged once per column panel (reused across
    // the rows). It's a 2-way interleave, so vectorize across columns entirely
    // and vectorize the K-run to get vector interleave code.
    Var ko("ko"), ki("ki"), lko("lko"), lki("lki");
    Bf.compute_at(mm.in(), xp)
        .split_storage(_1, ko, ki, 2)
        .reorder_storage(ki, _0, ko)
        .split(_1, lko, lki, 2)
        .reorder(lki, _0, lko)
        .vectorize(lki)
        .vectorize(_0);

    Func result = mm.in();

    fill_buffer_a_bf16(A, row, acc);
    fill_buffer_a_bf16(B, acc, col);  // a natural 2D (col, k) matrix

    Buffer<float> out(col, row);

    // Uncomment to check the asm
    // result.compile_to_llvm_assembly(Internal::get_test_tmp_dir() + "amx_matmul_bf16.ll", {A, B}, target);
    // result.compile_to_assembly(Internal::get_test_tmp_dir() + "amx_matmul.s", {A, B}, target);

    Target target = get_jit_target_from_environment();
    if (target.has_feature(Target::AVX512_SapphireRapids)) {
        result.realize(out);
    } else {
        // Just compile it to see if anything crashes
        result.compile_to_assembly(Internal::get_test_tmp_dir() + "amx_matmul.s", {A, B}, Target{"x86-64-linux-avx512_sapphirerapids"});
        result.compile_to_assembly(Internal::get_test_tmp_dir() + "amx_matmul_cuda.s", {A, B}, Target{"x86-64-linux-avx512_sapphirerapids-cuda"});
        return true;
    }

    // uncomment to check the matrices
    // std::cout << "Matrix A\n";
    // print_mat(A, row, acc);
    // std::cout << "Matrix B\n";
    // print_mat_rhs(B, acc, col);

    // std::cout << "result\n";
    // print_mat(out, row, col);

    for (int j = 0; j < row; ++j) {
        for (int i = 0; i < col; ++i) {
            float val = 0.f;
            for (int k = 0; k < acc; ++k) {
                val += static_cast<float>(A(k, j)) * static_cast<float>(B(i, k));
            }
            if (!equal_eps(val, out(i, j), 0.01f)) {
                std::cerr << "Invalid result at " << i << ", " << j << "\n"
                          << out(i, j) << " != " << val << "\n"
                          << "Matrix dims: " << row << "x" << col << "x" << acc << "\nTile dims: " << tile_x << "x" << tile_y << "x" << tile_r << "\n";
                return false;
            }
        }
    }

    return true;
}

auto matmul_ss = &matmul<int8_t, int8_t>;
auto matmul_us = &matmul<uint8_t, int8_t>;
auto matmul_su = &matmul<int8_t, uint8_t>;
auto matmul_uu = &matmul<uint8_t, uint8_t>;

// Two tile allocations of different shapes in one pipeline (e.g. two
// specializations of a matmul): each is lowered with its own shape.
bool two_tile_shapes() {
    const int col = 16, row = 16, acc = 16;
    Buffer<int8_t> A_buf(acc, row), B_buf(col, acc);
    fill_buffer_a(A_buf, row, acc);
    fill_buffer_a(B_buf, acc, col);

    Var x("x"), y("y"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
    RDom r(0, acc);
    Func out("out");
    std::vector<Func> ws;
    std::vector<Func> mms, bs;
    for (int i = 0; i < 2; i++) {
        Func Bf, mm;
        Bf(x, y) = B_buf(x, y);
        mm(x, y) = 0;
        mm(x, y) += widening_mul(A_buf(r, y), Bf(x, r));
        mms.push_back(mm);
        bs.push_back(Bf);
        ws.push_back(mm.in());
    }
    out(x, y) = ws[0](x, y) - ws[1](x, y) * 2;
    out.tile(x, y, xo, yo, xi, yi, 8, 8).vectorize(xi).unroll(yi);
    for (int i = 0; i < 2; i++) {
        int ty = i ? 4 : 8;
        Func Bf = bs[i], mm = mms[i], w = ws[i];

        Var ixi("ixi"), iyi("iyi"), ko("ko"), ki("ki");
        RVar rri("rri"), rro("rro");
        w.compute_at(out, xo).tile(x, y, ixi, iyi, 8, ty).vectorize(ixi).vectorize(iyi);
        mm.compute_at(w, x)
            .store_in(MemoryType::Tile)
            .tile(x, y, ixi, iyi, 8, ty)
            .vectorize(ixi)
            .vectorize(iyi);
        mm.update()
            .tile(x, y, ixi, iyi, 8, ty)
            .split(r, rro, rri, 4)
            .reorder(rri, ixi, iyi, rro, x, y)
            .atomic()
            .vectorize(rri)
            .vectorize(ixi)
            .vectorize(iyi);
        Bf.compute_at(out, xo)
            .split_storage(y, ko, ki, 4)
            .reorder_storage(ki, x, ko)
            .split(y, ko, ki, 4)
            .reorder(ki, x, ko)
            .vectorize(ki)
            .vectorize(x);
    }

    Target target = get_jit_target_from_environment();
    if (!target.has_feature(Target::AVX512_SapphireRapids)) {
        out.compile_to_assembly(Internal::get_test_tmp_dir() + "amx_two_tile_shapes.s", {},
                                Target{"x86-64-linux-avx512_sapphirerapids-no_asserts-no_runtime-no_bounds_query"});
        return true;
    }
    Buffer<int32_t> o = out.realize({col, row});
    for (int j = 0; j < row; j++) {
        for (int i = 0; i < col; i++) {
            int32_t val = 0;
            for (int k = 0; k < acc; k++) {
                val += static_cast<int32_t>(A_buf(k, j)) * static_cast<int32_t>(B_buf(i, k));
            }
            if (o(i, j) != -val) {
                std::cerr << "Two tile shapes: invalid result at " << i << ", " << j << ": " << o(i, j) << " != " << -val << "\n";
                return false;
            }
        }
    }
    return true;
}

bool run_tests(bool (*fn)(int, int, int, int, int, int, bool), int element_width) {
    struct Cfg {
        int col, row, acc, tx, ty, tr;
        bool intrin;
    };
    Cfg cfgs[] = {
        {2, 2, 16, 2, 2, 8 / element_width, true},
        {4, 4, 8, 4, 4, 8 / element_width, false},
        {32, 32, 32, 8, 8, 8 / element_width, true},
        {32, 32, 32, 8, 8, 4 / element_width, false},

        // Asymmetric tiles
        {32, 16, 32, 8, 4, 8 / element_width, true},
        {16, 32, 32, 4, 8, 8 / element_width, false},
        {32, 32, 32, 8, 4, 4 / element_width, true},
        {32, 32, 32, 4, 8, 4 / element_width, false},

        // Degenerate along I or J axis (a matrix-vector multiply)
        {8, 8, 64, 2, 1, 64 / element_width, false},

        {8, 8, 64, 1, 2, 64 / element_width, false},

        // Degenerate along both (a dot product)
        {1, 1, 64, 1, 1, 64 / element_width, false},

        // A matmul scheduled as individual dot products
        {8, 8, 64, 1, 1, 64 / element_width, false},

        // The size of the intermediate vector (and the number of multiplies
        // done) is IJK. AMX requires:
        // I <= 16,
        // K <= 64 / element_width
        // IJ <= 256
        // JK <= 1024 / element_width
        // IK <= 1024 / element_width
        // Under these constraints, IJK is maximized when I = J = 16, K = 64 / element_width.
        // So this is the setting that does the most work for us.
        {32, 32, 64, 16, 16, 64 / element_width, false},

        // Larger-than-native tiles (unsupported for now, may destructure into
        // multiple ops in future)
        // {64, 64, 64, 32, 16, 8 / element_width, true},
    };
    for (const auto &c : cfgs) {
        std::cerr << "Testing col=" << c.col << " row=" << c.row << " acc=" << c.acc
                  << " tx=" << c.tx << " ty=" << c.ty << " tr=" << c.tr << "\n";
        if (!fn(c.col, c.row, c.acc, c.tx, c.ty, c.tr, c.intrin)) {
            std::cerr << "Failed at col=" << c.col << " row=" << c.row << " acc=" << c.acc
                      << " tx=" << c.tx << " ty=" << c.ty << " tr=" << c.tr << "\n";
            return false;
        }
    }
    return true;
}

int main(int argc, char **argv) {
    // When the JIT target lacks AMX (AVX512_SapphireRapids), this test falls
    // back to compiling a hardcoded x86-64-linux-avx512_sapphirerapids target
    // to assembly, ignoring HL_JIT_TARGET. Only run that fallback once on the
    // host target rather than repeating identical assembly codegen on every
    // secondary target pass (ISA variants, 32-bit no-ext, wasm, hexagon, etc.).
    const Target target = get_jit_target_from_environment();
    if (!target.has_feature(Target::AVX512_SapphireRapids)) {
        auto strip_jit_and_sanitizers = [](const Target &t) {
            return t.without_feature(Target::JIT)
                .without_feature(Target::ASAN)
                .without_feature(Target::MSAN)
                .without_feature(Target::TSAN)
                .without_feature(Target::SanitizerCoverage);
        };
        if (strip_jit_and_sanitizers(target) != strip_jit_and_sanitizers(get_host_target())) {
            printf("[SKIP] AMX assembly fallback only runs on the host target.\n");
            return 0;
        }
    }

    printf("Running AMX matmul (signed/signed)\n");
    if (!run_tests(matmul_ss, 1)) {
        return 1;
    }

    printf("Running AMX matmul (signed/unsigned)\n");
    if (!run_tests(matmul_su, 1)) {
        return 1;
    }

    printf("Running AMX matmul (unsigned/signed)\n");
    if (!run_tests(matmul_us, 1)) {
        return 1;
    }

    printf("Running AMX matmul (unsigned/unsigned)\n");
    if (!run_tests(matmul_uu, 1)) {
        return 1;
    }

    printf("Running AMX matmul (bf16)\n");
    if (!run_tests(matmul_bf16, 2)) {
        return 1;
    }

    printf("Running AMX matmul (two tile shapes)\n");
    if (!two_tile_shapes()) {
        return 1;
    }

    printf("Success!\n");

    return 0;
}
