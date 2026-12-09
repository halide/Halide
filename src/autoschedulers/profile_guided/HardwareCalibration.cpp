#include "HardwareCalibration.h"

#include "SandboxedRunner.h"

#include "halide_benchmark.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

template<typename T>
struct ProbeCache {
    std::mutex mutex;
    std::map<std::string, T> values;
};

// Returns the cached result for `key`, measuring it first with `measure(jit_target)` (`target`
// without profiling or `NoRuntime`). Records `T{}` when the host cannot run `target` code or the
// measurement throws.
template<typename T, typename Measure>
T cached_probe(ProbeCache<T> &cache, const Target &target, const std::string &key, Measure &&measure) {
    std::lock_guard<std::mutex> lock(cache.mutex);
    auto it = cache.values.find(key);
    if (it != cache.values.end()) {
        return it->second;
    }
    T result{};
    if (can_host_jit_execute(target)) {
        try {
            result = measure(target.without_feature(Target::Profile).without_feature(Target::NoRuntime));
        } catch (...) {
            result = T{};
        }
    }
    cache.values[key] = result;
    return result;
}

struct GPUAllocationAndLaunchProbe {
    double launch_ns = 0.0;
    double alloc_ns_per_byte = 0.0;
};

GPUAllocationAndLaunchProbe probe_gpu_launch_and_alloc(const Target &target) {
    if (!target.has_gpu_feature()) {
        return {};
    }
    static ProbeCache<GPUAllocationAndLaunchProbe> cache;
    return cached_probe(cache, target, target.to_string(), [](const Target &jit_target) {
        auto measure_delta_ns = [&](int w, int h, double min_sec) -> double {
            Buffer<uint16_t> in(w, h), res(w, h);
            in.fill(1);
            in.set_host_dirty();
            ImageParam ip(UInt(16), 2, "pg_gpu_probe_in");
            ip.set(in);
            Var x("x"), y("y"), xi("xi"), yi("yi");
            auto sched = [&](Func f) { f.gpu_tile(x, y, xi, yi, 32, 8); };
            Func single("pg_gpu_single"), tmp("pg_gpu_tmp"), pair("pg_gpu_pair");
            single(x, y) = ip(x, y) + uint16_t(1);
            tmp(x, y) = ip(x, y) + uint16_t(1);
            pair(x, y) = tmp(x, y) + uint16_t(1);
            sched(single);
            sched(pair);
            tmp.compute_root();
            sched(tmp);
            single.compile_jit(jit_target);
            pair.compile_jit(jit_target);
            single.realize(res, jit_target);
            res.device_sync();
            pair.realize(res, jit_target);
            res.device_sync();
            Tools::BenchmarkConfig cfg;
            cfg.min_time = min_sec;
            cfg.max_time = 2.0 * min_sec;
            const double t_single = Tools::benchmark(
                                        [&]() {
                                            single.realize(res, jit_target);
                                            res.device_sync();
                                        },
                                        cfg)
                                        .wall_time;
            const double t_pair = Tools::benchmark(
                                      [&]() {
                                          pair.realize(res, jit_target);
                                          res.device_sync();
                                      },
                                      cfg)
                                      .wall_time;
            // Notice `t_single` includes one `device_sync()` and `t_pair` includes one `device_sync()`
            // with 2 dispatches; `t_pair - t_single` isolates 1 extra kernel launch + intermediate
            // allocation + intermediate read/write traffic (negligible at 64x64 = 8 KB).
            return (std::max)(0.0, (t_pair - t_single) * 1e9);
        };

        GPUAllocationAndLaunchProbe out;
        const double small_delta_ns = measure_delta_ns(64, 64, 0.06);
        const int big_w = 1600, big_h = 2624;
        const double big_bytes = static_cast<double>(big_w) * big_h * sizeof(uint16_t);
        const double big_delta_ns = measure_delta_ns(big_w, big_h, 0.08);
        out.launch_ns = (std::max)(1000.0, small_delta_ns);
        // Subtract the small-grid launch delta and a conservative ~200 GB/s unified/VRAM streaming
        // pass (`2 * bytes / 200`) to isolate per-call device buffer allocation overhead.
        const double est_rw_ns = (2.0 * big_bytes) / 200.0;
        out.alloc_ns_per_byte =
            (std::max)(0.0, (big_delta_ns - out.launch_ns - est_rw_ns) / big_bytes);
        return out;
    });
}

}  // namespace

double gpu_kernel_launch_ns(const Target &target) {
    if (!target.has_gpu_feature()) {
        return 0.0;
    }
    return probe_gpu_launch_and_alloc(target).launch_ns;
}

double intermediate_alloc_ns_per_byte(const Target &target) {
    if (target.has_gpu_feature()) {
        return probe_gpu_launch_and_alloc(target).alloc_ns_per_byte;
    }
    static ProbeCache<double> cache;
    return cached_probe(cache, target, target.to_string(), [](const Target &jit_target) {
        // A pointwise uint16 pass over 8 MB costs ~0.15 ms; as an intermediate it costs that plus the
        // allocation, so (producer + consumer) - consumer - producer-into-reused-buffer isolates it.
        const int w = 1600, h = 2624;
        Buffer<uint16_t> in(w, h), out(w, h);
        in.fill(1);
        ImageParam ip(UInt(16), 2, "pg_alloc_in");
        ip.set(in);
        Var x("x"), y("y"), yo("yo"), yi("yi");
        auto sched = [&](Func f) { f.split(y, yo, yi, 64).parallel(yo).vectorize(x, 16); };
        Func single("pg_alloc_single"), tmp("pg_alloc_tmp"), pair("pg_alloc_pair");
        single(x, y) = ip(x, y) + 1;
        tmp(x, y) = ip(x, y) + 1;
        pair(x, y) = tmp(x, y) + 1;
        sched(single);
        sched(pair);
        tmp.compute_root();
        sched(tmp);
        single.compile_jit(jit_target);
        pair.compile_jit(jit_target);
        Tools::BenchmarkConfig cfg;
        cfg.min_time = 0.2;
        const double t_single = Tools::benchmark([&]() { single.realize(out, jit_target); }, cfg).wall_time;
        const double t_pair = Tools::benchmark([&]() { pair.realize(out, jit_target); }, cfg).wall_time;
        return (std::max)(0.0, (t_pair - 2.0 * t_single) * 1e9 / (static_cast<double>(w) * h * sizeof(uint16_t)));
    });
}

double sustained_stencil_gops(const Target &target) {
    static ProbeCache<double> cache;
    return cached_probe(cache, target, target.to_string(), [](const Target &jit_target) {
        // A 4 MB float input stays in LLC/SLC, so the stencil measures sustained compute+load throughput.
        const int w = 1024, h = 1024;
        Buffer<float> in(w + 2, h + 2), out(w, h);
        in.fill(1.0f);
        in.set_host_dirty();
        ImageParam ip(Float(32), 2, "pg_gops_in");
        ip.set(in);
        Var x("x"), y("y"), yo("yo"), yi("yi"), xi("xi");
        Func stencil("pg_gops_stencil");
        Expr sum;
        for (int dy = 0; dy < 3; ++dy) {
            for (int dx = 0; dx < 3; ++dx) {
                Expr tap = ip(x + dx, y + dy) * (1.0f + 0.125f * (3 * dy + dx));
                sum = sum.defined() ? sum + tap : tap;
            }
        }
        stencil(x, y) = sum;
        if (jit_target.has_gpu_feature()) {
            stencil.gpu_tile(x, y, xi, yi, 32, 8);
        } else {
            stencil.split(y, yo, yi, 16).parallel(yo).vectorize(x, jit_target.natural_vector_size<float>() * 2);
        }
        stencil.compile_jit(jit_target);
        if (jit_target.has_gpu_feature()) {
            stencil.realize(out, jit_target);
            out.device_sync();
        }
        Tools::BenchmarkConfig cfg;
        cfg.min_time = 0.08;
        cfg.max_time = 0.20;
        const double t = Tools::benchmark(
                             [&]() {
                                 stencil.realize(out, jit_target);
                                 if (jit_target.has_gpu_feature()) {
                                     out.device_sync();
                                 }
                             },
                             cfg)
                             .wall_time;
        // 9 loads, 9 multiplies, 8 adds per point.
        return t > 0.0 ? 26.0 * w * h / (t * 1e9) : 0.0;
    });
}

double sustained_dram_bandwidth_gbps(const Target &target, uint64_t llc_bytes) {
    // Size the two-buffer working set (`8 * n` bytes) well past `llc_bytes` (clamped to 64..256 MB).
    const uint64_t min_ws_bytes =
        std::clamp(llc_bytes > 0 ? (llc_bytes * 3ULL) : (128ULL << 20), 64ULL << 20, 256ULL << 20);
    const int n = static_cast<int>((min_ws_bytes / 8ULL + 4095ULL) & ~uint64_t{4095});
    static ProbeCache<double> cache;
    return cached_probe(cache, target, target.to_string() + "|n=" + std::to_string(n), [n](const Target &jit_target) {
        Buffer<float> in(n), out(n);
        in.fill(1.0f);
        out.fill(0.0f);
        in.set_host_dirty();
        ImageParam ip(Float(32), 1, "pg_dram_in");
        ip.set(in);
        Var x("x"), xo("xo"), xi("xi");
        Func scale("pg_dram_scale");
        scale(x) = ip(x) * 3.0f;
        if (jit_target.has_gpu_feature()) {
            scale.gpu_tile(x, xo, xi, 256);
        } else {
            scale.split(x, xo, xi, 1 << 14)
                .parallel(xo)
                .vectorize(xi, jit_target.natural_vector_size<float>() * 4);
        }
        scale.compile_jit(jit_target);
        scale.realize(out, jit_target);
        if (jit_target.has_gpu_feature()) {
            out.device_sync();
        }
        Tools::BenchmarkConfig cfg;
        cfg.min_time = 0.06;
        cfg.max_time = 0.16;
        const double sec = Tools::benchmark(
                               [&]() {
                                   scale.realize(out, jit_target);
                                   if (jit_target.has_gpu_feature()) {
                                       out.device_sync();
                                   }
                               },
                               cfg)
                               .wall_time;
        return sec > 0.0 ? (8.0 * static_cast<double>(n)) / (sec * 1e9) : 0.0;
    });
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
