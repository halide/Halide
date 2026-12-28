// On an x86 host with AMX (AVX512_SapphireRapids), lowering runs AMX tile
// extraction over the pipeline, including GPU kernels. A CUDA kernel's WMMA
// fragments also use MemoryType::Tile, so ExtractTileOperations must skip GPU
// loops and leave those Tile allocations to the device backend. Compiling for
// CUDA embeds the PTX in the host assembly, so no device is needed.

#include "Halide.h"
#include "halide_test_dirs.h"
#include <cstdio>
#include <string>

using namespace Halide;

int main(int argc, char **argv) {
    const int M = 32, N = 32, K = 32, tile = 16;

    ImageParam A(Float(16), 2, "A"), B(Float(16), 2, "B");
    Var x("x"), y("y"), kk("kk"), yy("yy"), xx("xx");
    RDom k(0, K, "k");
    Func prod("prod"), out("out"), Am("Am"), Bm("Bm");

    Am(kk, yy) = A(kk, yy);
    Bm(xx, kk) = B(xx, kk);
    prod(x, y) = 0.f;
    prod(x, y) += cast<float>(Am(k, y)) * cast<float>(Bm(x, k));
    out(x, y) = prod(x, y);

    Var xi("xi"), yi("yi"), mmxi("mmxi"), mmyi("mmyi"), rxi("rxi"), ryi("ryi");
    RVar ko("ko"), ki("ki");

    out.bound(x, 0, N)
        .bound(y, 0, M)
        .tile(x, y, xi, yi, N, M)
        .tile(xi, yi, mmxi, mmyi, tile, tile)
        .gpu_blocks(x, y)
        .reorder(mmxi, mmyi, xi, yi, x, y)
        .unroll(xi)
        .unroll(yi)
        .vectorize(mmxi)
        .vectorize(mmyi);

    prod.compute_at(out, x)
        .store_in(MemoryType::Tile)
        .tile(x, y, rxi, ryi, tile, tile)
        .vectorize(rxi)
        .vectorize(ryi)
        .unroll(x)
        .unroll(y);

    prod.update()
        .split(k, ko, ki, tile)
        .tile(x, y, rxi, ryi, tile, tile)
        .reorder(ki, rxi, ryi, x, y, ko)
        .unroll(x)
        .unroll(y)
        .atomic()
        .vectorize(ki)
        .vectorize(rxi)
        .vectorize(ryi);

    for (Func f : {Am, Bm}) {
        Var a = f.args()[0], b = f.args()[1], ao("ao"), ai("ai"), bo("bo"), bi("bi");
        f.compute_at(prod, ko)
            .store_in(MemoryType::Tile)
            .split(a, ao, ai, tile)
            .split(b, bo, bi, tile)
            .reorder(ai, bi, ao, bo)
            .unroll(ao)
            .unroll(bo)
            .vectorize(ai)
            .vectorize(bi);
    }

    Target t("x86-64-linux-avx512_sapphirerapids-cuda-cuda_capability_70-no_asserts-no_runtime");
    std::string path = Internal::get_test_tmp_dir() + "gpu_tile_with_amx_host.s";
    out.compile_to_assembly(path, {A, B}, "out", t);

    printf("Success!\n");
    return 0;
}
