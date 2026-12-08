// Measures machine bandwidth ceilings for `ceilings.py` and `HardwareProfile` JSON files:
// STREAM-scale bandwidth from DRAM and from cache, as JIT-compiled Halide kernels on the given
// target (a GPU target measures device DRAM bandwidth only).
//
// Build against an installed Halide, e.g.:
//   c++ -std=c++17 -O2 roofline_probe.cpp -I<prefix>/include -I<prefix>/share/tools \
//       -L<prefix>/lib -lHalide -Wl,-rpath,<prefix>/lib -o roofline_probe
// Usage: roofline_probe [target=host] [llc_mb=8] > machine.json

#include "Halide.h"
#include "halide_benchmark.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

using namespace Halide;

namespace {

struct Options {
    Target target = get_jit_target_from_environment();
    double llc_mb = 8.0;
};

// Best-case seconds of one realization of `f` into `out`, synchronizing GPU work.
double time_realize(Func f, Buffer<float> &out, const Target &t) {
    f.compile_jit(t);
    auto run = [&]() {
        f.realize(out, t);
        out.device_sync();
    };
    run();
    Tools::BenchmarkConfig cfg;
    cfg.min_time = 0.5;
    return Tools::benchmark(run, cfg).wall_time;
}

void schedule_1d(Func f, const Var &x, const Target &t, int vec) {
    if (t.has_gpu_feature()) {
        Var xo("xo"), xi("xi");
        f.gpu_tile(x, xo, xi, 256);
    } else {
        Var xo("xo"), xi("xi");
        f.split(x, xo, xi, 1 << 14).parallel(xo).vectorize(xi, vec);
    }
}

// STREAM scale (`out = k * in`) over `n` floats; bytes moved = 8 * n.
double stream_scale_gbps(int64_t n, const Target &t) {
    Buffer<float> in(static_cast<int>(n)), out(static_cast<int>(n));
    in.fill(1.0f);
    out.fill(0.0f);
    ImageParam ip(Float(32), 1, "rp_in");
    ip.set(in);
    Var x("x");
    Func scale("rp_scale");
    scale(x) = ip(x) * 3.0f;
    schedule_1d(scale, x, t, t.natural_vector_size<float>() * 4);
    const double sec = time_realize(scale, out, t);
    return 8.0 * static_cast<double>(n) / sec * 1e-9;
}

// Each of `threads` CPU tasks scales its own `bytes / threads` chunk in place `reps` times, so
// the chunks stay cache resident and one parallel launch is amortized over every pass.
double cache_scale_gbps(double bytes, int threads, const Target &t) {
    constexpr int reps = 64;
    const int chunk = (std::max)(1024, static_cast<int>(bytes / sizeof(float) / threads)) & ~1023;
    Buffer<float> out(chunk, threads);
    Var x("x"), c("c");
    RDom r(0, reps);
    Func scale("rp_cache_scale");
    scale(x, c) = cast<float>(x);
    scale(x, c) = scale(x, c) * 0.999f + r;
    scale.parallel(c).vectorize(x, t.natural_vector_size<float>() * 4);
    scale.update().reorder(x, r, c).parallel(c).vectorize(x, t.natural_vector_size<float>() * 4);
    const double sec = time_realize(scale, out, t);
    return 8.0 * reps * static_cast<double>(chunk) * threads / sec * 1e-9;
}

}  // namespace

int main(int argc, char **argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind("target=", 0) == 0) {
            opt.target = Target(arg.substr(7));
        } else if (arg.rfind("llc_mb=", 0) == 0) {
            opt.llc_mb = std::atof(arg.c_str() + 7);
        } else {
            std::fprintf(stderr, "Usage: %s [target=host] [llc_mb=8]\n", argv[0]);
            return 1;
        }
    }
    // 256 MB arrays always come from DRAM; the cache test spreads `llc_mb` over one chunk per
    // hardware thread, like a parallel loop over cache-resident tiles. GPUs only get DRAM.
    const int64_t dram_n = int64_t{64} << 20;
    const double dram = stream_scale_gbps(dram_n, opt.target);
    const int threads = (std::max)(1u, std::thread::hardware_concurrency());
    const double llc = opt.target.has_gpu_feature() ? 0.0 : cache_scale_gbps(opt.llc_mb * (1 << 20), threads, opt.target);
    std::printf("{\n  \"target\": \"%s\",\n  \"dram_gbps\": %.1f,\n  \"llc_gbps\": %.1f,\n"
                "  \"llc_test_mb\": %.1f\n}\n",
                opt.target.to_string().c_str(), dram, llc, opt.llc_mb);
    return 0;
}
