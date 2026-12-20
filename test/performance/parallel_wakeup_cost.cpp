#include "Halide.h"
#include <chrono>
#include <cstdio>
#include <thread>

#ifndef _WIN32
#include <sys/resource.h>
#endif

using namespace Halide;

#ifndef _WIN32
double cpu_seconds() {
    rusage r;
    getrusage(RUSAGE_SELF, &r);
    return (r.ru_utime.tv_sec + r.ru_stime.tv_sec) +
           (r.ru_utime.tv_usec + r.ru_stime.tv_usec) * 1e-6;
}
#endif

int main(int argc, char **argv) {
#ifdef _WIN32
    printf("[SKIP] getrusage is not available on Windows.\n");
    return 0;
#else
    Target target = get_jit_target_from_environment();
    if (target.arch == Target::WebAssembly) {
        printf("[SKIP] Performance tests are meaningless and/or misleading under WebAssembly interpreter.\n");
        return 0;
    }

    // A parallel loop whose tasks are so cheap that the calling thread
    // finishes all of them before any sleeping worker it wakes gets going.
    // The woken workers should find nothing to do and wake no more workers,
    // so the CPU time per call shouldn't grow with the number of threads.
    Func f;
    Var x;
    f(x) = x;
    f.parallel(x);

    Buffer<int> out(64);
    Callable c = f.compile_to_callable({});

    const int iters = 200;
    double cost[2];
    const int threads[2] = {2, 64};
    for (int i = 0; i < 2; i++) {
        Halide::Internal::JITSharedRuntime::set_num_threads(threads[i]);
        if (c(out) != 0) {
            return 1;
        }
        double best = 1e10;
        for (int trial = 0; trial < 3; trial++) {
            double cpu = 0;
            for (int j = 0; j < iters; j++) {
                // Give the workers time to fall asleep.
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                double t0 = cpu_seconds();
                if (c(out) != 0) {
                    return 1;
                }
                // Give any workers that were woken time to go back to sleep,
                // so that their CPU time is counted.
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                cpu += cpu_seconds() - t0;
            }
            best = std::min(best, cpu / iters);
        }
        cost[i] = best;
        printf("%d threads: %f us of CPU time per call\n", threads[i], best * 1e6);
    }

    if (cost[1] > cost[0] * 4 + 50e-6) {
        printf("Waking idle workers for a tiny parallel loop costs too much CPU time "
               "with %d threads: %f us vs %f us with %d threads\n",
               threads[1], cost[1] * 1e6, cost[0] * 1e6, threads[0]);
        return 1;
    }

    printf("Success!\n");
    return 0;
#endif
}
