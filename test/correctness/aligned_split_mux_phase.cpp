#include "Halide.h"
#include <stdio.h>

// A minimal distillation of a demosaicer scheduled with aligned splits. A
// demosaicer selects which interpolation to apply from the position within the
// sensor's colour filter pattern -- a mux over (x - offset) % period, where the
// period is 2 for a Bayer sensor and 6 for an X-Trans one -- and is scheduled
// with a split aligned to that same offset precisely so that the phase is
// constant across every tile, letting the mux resolve at compile time.
//
// For that to happen the compiler has to see two things. The alignment the
// split adds into the reconstructed loop variable has to cancel against the
// subtraction at the use site, even though the split binds that variable to a
// LetStmt and the offset is a runtime value (see the aligned_split() rewrite
// rule in Simplify_Add.cpp). And the vectorized loop has to be deinterleaved
// by the period, so that each of the resulting slices has a phase of its own
// (see Deinterleave.cpp).
//
// Neither may depend on knowing that the offset lies within [0, period).
// align_bounds reduces the offset modulo the period, so then the simplifier has
// to cancel off % period against off.

using namespace Halide;
using namespace Halide::Internal;

class MuxCounter : public IRVisitor {
    using IRVisitor::visit;

    void visit(const Call *op) override {
        IRVisitor::visit(op);
        if (op->is_intrinsic(Call::IntrinsicOp::mux)) {
            mux_count++;
        }
    }

public:
    int mux_count{0};
};

int test(int period, bool gpu, bool bounded_offset) {
    const int width = 1024;
    // The tile has to be a whole number of periods for the phase to be the
    // same in every tile, and the vector a whole number of periods for each
    // deinterleaved slice to have a single phase.
    const int tile = period * 64;
    const int vec = period * 2;

    Var x{"x"}, xo{"xo"}, xi{"xi"}, xio{"xio"}, xii{"xii"};
    Param<int> off{"off"};
    if (bounded_offset) {
        off.set_range(0, period - 1);
    }

    // One phase per position in the pattern.
    std::vector<Expr> phases;
    for (int i = 0; i < period; i++) {
        phases.push_back(x * (i + 1) + i);
    }

    Func prod{"prod"};
    prod(x) = mux((x - off) % period, phases);

    Func out{"out"};
    out(x) = prod(x);

    out.output_buffer().dim(0).set_min(0);

    if (gpu) {
        // One tile per block, and on GPU the vector is a single period (or
        // half of one for X-Trans: OpenCL C has no vectors of 6). The
        // producer is staged per tile in local memory with dense vector
        // stores at offsets that are multiples of the vector width.
        const int gpu_vec = (period == 6) ? 3 : period;
        out.aligned_split(x, xo, xi, tile, off, TailStrategy::GuardWithIf)
            .gpu_blocks(xo)
            .split(xi, xio, xii, gpu_vec)
            .gpu_threads(xio)
            .vectorize(xii);

        prod.compute_at(out, xo)
            .align_bounds(x, period, off)
            .gpu_threads(x)
            .vectorize(x, gpu_vec, TailStrategy::RoundUp);
    } else {
        // The consumer is tiled with a split aligned to the same offset, so every
        // tile starts at a position congruent to off.
        out.aligned_split(x, xo, xi, tile, off, TailStrategy::GuardWithIf)
            .vectorize(xi)
            .never_partition_all();

        // The producer is computed per tile. align_bounds keeps its min congruent
        // to off as well, so its phase really is constant, and then it is split
        // again to vectorize.
        prod.compute_at(out, xo)
            .never_partition_all()
            .align_bounds(x, period, off)
            .vectorize(x, vec, TailStrategy::RoundUp);
    }

    Pipeline p(out);

    // Every phase is known at compile time, so no mux should survive lowering.
    // The GPU kernels are compiled to device code by the time we get a
    // Module, so only the CPU schedule is inspected.
    if (!gpu) {
        Module m = p.compile_to_module({off}, "aligned_split_mux_phase");
        MuxCounter checker;
        m.functions().front().body.accept(&checker);
        if (checker.mux_count != 0) {
            printf("Period %d (%s offset): expected 0 muxes, got %d\n",
                   period, bounded_offset ? "bounded" : "unbounded", checker.mux_count);
            return 1;
        }
    }

    // And it still has to compute the right thing. Without a declared range,
    // that includes offsets outside of the pattern.
    const int min_offset = bounded_offset ? 0 : -period - 1;
    const int max_offset = bounded_offset ? period - 1 : 2 * period;
    for (int o = min_offset; o <= max_offset; o++) {
        off.set(o);
        Buffer<int> result = p.realize({width});
        result.copy_to_host();
        for (int i = 0; i < width; i++) {
            int phase = (((i - o) % period) + period) % period;
            int correct = i * (phase + 1) + phase;
            if (result(i) != correct) {
                printf("Period %d, off = %d: result(%d) = %d instead of %d\n",
                       period, o, i, result(i), correct);
                return 1;
            }
        }
    }

    return 0;
}

int main(int argc, char **argv) {
    // Bayer, a three-phase pattern, and X-Trans.
    bool gpu = get_jit_target_from_environment().has_gpu_feature();
    for (int period : {2, 3, 6}) {
        for (bool bounded_offset : {true, false}) {
            if (test(period, false, bounded_offset) != 0) {
                return 1;
            }
            if (gpu) {
                printf("Testing the GPU schedule, period %d\n", period);
                if (test(period, true, bounded_offset) != 0) {
                    return 1;
                }
            }
        }
    }

    printf("Success!\n");
    return 0;
}
