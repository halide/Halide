#include "Halide.h"
#include <cstdio>

using namespace Halide;

namespace {

struct Params {
    // The type of the two matrices being multiplied. Floats accumulate into
    // float32, and integers into int32.
    Type operand = Float(32);
    // The size of the matrices.
    int M = 64, N = 64, K = 64;
    // How much of the reduction each matrix multiply does.
    int tile_k = 4;
    // How many ZA tiles of accumulator to use, in each dimension.
    int tiles_m = 1, tiles_n = 1;
    // Whether each input matrix is stored with its rows or its columns dense.
    bool a_transposed = false, b_transposed = false;
    // Whether to start the accumulator from a matrix in memory rather than
    // from zero.
    bool init_from_memory = false;
    // Whether the output is stored with its columns dense rather than its rows.
    bool out_transposed = false;
};

std::ostream &operator<<(std::ostream &s, const Params &p) {
    return s << p.M << "x" << p.N << "x" << p.K << " with K step " << p.tile_k
             << ", " << p.tiles_m << "x" << p.tiles_n << " tiles, a"
             << (p.a_transposed ? "T" : "") << " b" << (p.b_transposed ? "T" : "")
             << " of " << p.operand
             << (p.init_from_memory ? ", accumulator initialized from memory" : "")
             << (p.out_transposed ? ", transposed output" : "");
}

// Small non-negative integers, which every type here represents exactly, and
// which keep the dot products exact in the accumulator too. That lets the
// results be checked for equality rather than to a tolerance.
void fill(Buffer<> buf) {
    Type t = buf.type();
    for (int y = 0; y < buf.height(); y++) {
        for (int x = 0; x < buf.width(); x++) {
            int v = rand() & 3;
            if (t == Float(32)) {
                buf.as<float>()(x, y) = (float)v;
            } else if (t == Float(16)) {
                buf.as<float16_t>()(x, y) = float16_t((float)v);
            } else if (t == BFloat(16)) {
                buf.as<bfloat16_t>()(x, y) = bfloat16_t((float)v);
            } else if (t == Int(8)) {
                buf.as<int8_t>()(x, y) = (int8_t)v;
            } else if (t == UInt(8)) {
                buf.as<uint8_t>()(x, y) = (uint8_t)v;
            } else if (t == Int(16)) {
                buf.as<int16_t>()(x, y) = (int16_t)v;
            } else if (t == UInt(16)) {
                buf.as<uint16_t>()(x, y) = (uint16_t)v;
            } else {
                assert(false && "unhandled operand type");
            }
        }
    }
}

double read(const Buffer<> &buf, int x, int y) {
    Type t = buf.type();
    if (t == Float(16)) {
        return (double)Buffer<const float16_t>(buf)(x, y);
    } else if (t == BFloat(16)) {
        return (double)Buffer<const bfloat16_t>(buf)(x, y);
    } else if (t == Float(32)) {
        return Buffer<const float>(buf)(x, y);
    } else if (t == Int(8)) {
        return Buffer<const int8_t>(buf)(x, y);
    } else if (t == UInt(8)) {
        return Buffer<const uint8_t>(buf)(x, y);
    } else if (t == Int(16)) {
        return Buffer<const int16_t>(buf)(x, y);
    } else if (t == UInt(16)) {
        return Buffer<const uint16_t>(buf)(x, y);
    } else if (t == Int(32)) {
        return Buffer<const int32_t>(buf)(x, y);
    }
    assert(false && "unhandled buffer type");
    return 0;
}

bool test(const Params &p, int tile) {
    // Halide indexes matrices with the dense dimension first, so A(k, y) is a
    // row-major M x K matrix, and A(y, k) is a column-major one.
    Buffer<> A(p.operand, p.a_transposed ? p.M : p.K, p.a_transposed ? p.K : p.M);
    Buffer<> B(p.operand, p.b_transposed ? p.K : p.N, p.b_transposed ? p.N : p.K);
    fill(A);
    fill(B);

    Var x("x"), y("y");
    RDom k(0, p.K, "k");
    Func prod("prod"), out("out"), init("init");

    Expr a = p.a_transposed ? A(y, k) : A(k, y);
    Expr b = p.b_transposed ? B(k, x) : B(x, k);
    Type acc_type = p.operand.is_float() ? Float(32) : Int(32);
    init(x, y) = cast(acc_type, (x * 3 + y) % 7);
    prod(x, y) = p.init_from_memory ? init(x, y) : cast(acc_type, 0);
    prod(x, y) += cast(acc_type, a) * cast(acc_type, b);
    out(x, y) = prod(x, y);

    Var xi("xi"), yi("yi"), mmxi("mmxi"), mmyi("mmyi"), rxi("rxi"), ryi("ryi");
    RVar rro("rro"), rri("rri");

    // Each iteration of the streaming loop computes a block of ZA tiles, which
    // are the innermost two (vectorized) dimensions.
    out.bound(x, 0, p.N)
        .bound(y, 0, p.M)
        .tile(x, y, xi, yi, tile * p.tiles_n, tile * p.tiles_m)
        .tile(xi, yi, mmxi, mmyi, tile, tile)
        .reorder(mmxi, mmyi, xi, yi, x, y)
        .unroll(xi)
        .unroll(yi)
        .vectorize(mmxi)
        .vectorize(mmyi)
        .sme_streaming(y);

    prod.compute_at(out, x)
        .store_in(MemoryType::Tile)
        .tile(x, y, rxi, ryi, tile, tile)
        .vectorize(rxi)
        .vectorize(ryi)
        .unroll(x)
        .unroll(y);

    prod.update()
        .tile(x, y, rxi, ryi, tile, tile)
        .split(k, rro, rri, p.tile_k)
        .reorder(rri, rxi, ryi, x, y, rro)
        .unroll(x)
        .unroll(y)
        .atomic()
        .vectorize(rri)
        .vectorize(rxi)
        .vectorize(ryi);

    if (p.init_from_memory) {
        init.compute_root();
    }

    if (p.out_transposed) {
        out.output_buffer().dim(0).set_stride(p.M).dim(1).set_stride(1);
    }

    // A transposed output is a view of a buffer with the dimensions swapped, so
    // its columns are dense in memory instead of its rows.
    Buffer<> result_storage(acc_type, p.out_transposed ? p.M : p.N,
                            p.out_transposed ? p.N : p.M);
    Buffer<> result =
        p.out_transposed ? result_storage.transposed(0, 1) : result_storage;
    out.realize(result);

    for (int j = 0; j < p.M; j++) {
        for (int i = 0; i < p.N; i++) {
            double ref = p.init_from_memory ? (double)((i * 3 + j) % 7) : 0.0;
            for (int l = 0; l < p.K; l++) {
                ref += read(A, p.a_transposed ? j : l, p.a_transposed ? l : j) *
                       read(B, p.b_transposed ? l : i, p.b_transposed ? i : l);
            }
            if (read(result, i, j) != ref) {
                std::cerr << "Mismatch at " << i << ", " << j << ": "
                          << read(result, i, j) << " != " << ref << "\n"
                          << "For matmul of " << p << "\n";
                return false;
            }
        }
    }
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    Target target = get_jit_target_from_environment();
    if (!target.has_feature(Target::SME2)) {
        printf("[SKIP] SME matrix multiplies require SME2.\n");
        return 0;
    }
    // A ZA tile holds a 32-bit element per lane of a streaming vector on each
    // side.
    const int tile = target.sme_streaming_vector_bits() / 32;

    auto make_params = [](const auto &set) {
        Params p;
        set(p);
        return p;
    };

    std::vector<Params> params;
    for (Type t : {Float(32), Float(16), BFloat(16), Int(8), UInt(8), Int(16), UInt(16)}) {
        for (bool a_t : {false, true}) {
            for (bool b_t : {false, true}) {
                params.push_back(make_params([&](Params &p) {
                    p.operand = t;
                    p.a_transposed = a_t;
                    p.b_transposed = b_t;
                }));
            }
        }
    }
    params.push_back(make_params([](Params &p) { p.tile_k = 2; }));
    params.push_back(make_params([](Params &p) { p.tile_k = 16; }));
    params.push_back(make_params([](Params &p) { p.init_from_memory = true; }));
    params.push_back(make_params([](Params &p) { p.out_transposed = true; }));
    params.push_back(make_params([](Params &p) {
        p.tiles_m = 2;
        p.tiles_n = 2;
    }));
    params.push_back(make_params([](Params &p) {
        p.operand = Int(8);
        p.tiles_m = 2;
        p.tiles_n = 2;
        p.init_from_memory = true;
        p.out_transposed = true;
    }));

    for (const Params &p : params) {
        if (!test(p, tile)) {
            return 1;
        }
    }

    printf("Success!\n");
    return 0;
}
