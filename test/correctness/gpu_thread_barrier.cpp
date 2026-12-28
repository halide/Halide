#include "Halide.h"
#include <stdio.h>
#include <string>
#include <vector>

using namespace Halide;
using namespace Halide::Internal;

class CountBarriers : public IRVisitor {
public:
    int count;
    std::vector<int> masks;

    CountBarriers()
        : count(0) {
    }

protected:
    using IRVisitor::visit;

    void visit(const Call *op) override {
        if (op->is_intrinsic(Call::gpu_thread_barrier)) {
            count++;
            if (!op->args.empty()) {
                if (auto m = as_const_int(op->args[0])) {
                    masks.push_back((int)*m);
                }
            }
        }
        IRVisitor::visit(op);
    }
};

class CheckBarrierCount : public IRMutator {
    int correct;
    int expected_mask;

public:
    CheckBarrierCount(int correct, int expected_mask = -1)
        : correct(correct), expected_mask(expected_mask) {
    }
    using IRMutator::mutate;

    Stmt mutate(const Stmt &s) override {
        CountBarriers c;
        s.accept(&c);

        if (c.count != correct) {
            printf("There were %d barriers. There were supposed to be %d\n", c.count, correct);
            exit(1);
        }

        if (expected_mask >= 0) {
            if ((int)c.masks.size() != correct) {
                printf("Expected %d constant barrier masks, got %zu\n", correct, c.masks.size());
                exit(1);
            }
            for (int m : c.masks) {
                if (m != expected_mask) {
                    printf("Barrier had fence mask %d, expected %d\n", m, expected_mask);
                    exit(1);
                }
            }
        }

        return s;
    }
};

class FindGPUSource : public IRVisitor {
    using IRVisitor::visit;

    void visit(const Variable *op) override {
        if (op->image.defined() &&
            ends_with(op->image.name(), "_gpu_source_kernels")) {
            const char *data = (const char *)op->image.data();
            source += std::string(data, data + op->image.number_of_elements());
        }
    }

public:
    std::string source;
};

size_t count_occurrences(const std::string &haystack, const std::string &needle) {
    size_t count = 0;
    for (size_t pos = haystack.find(needle); pos != std::string::npos;
         pos = haystack.find(needle, pos + needle.size())) {
        count++;
    }
    return count;
}

// A single-warp/SIMD-group kernel (gpu_lanes only, no gpu_threads) that stages
// a tile through GPUShared memory inside a serial reduction loop and reads it
// across lanes. Both the intra-iteration RAW barrier and the loop-end WAR
// barrier must be emitted with a shared memory fence.
Func make_lane_shared_loop(const Buffer<int> &in, int iters) {
    Var x("x"), xo("xo"), xi("xi");
    RDom r(0, iters, "r");
    Func stage("stage"), acc("acc"), out("out");

    stage(x) = in(x);
    acc(x) = 0;
    acc(x) += stage(r * 32 + ((x % 32 + 17) % 32));
    out(x) = acc(x);

    out.split(x, xo, xi, 32, TailStrategy::RoundUp).gpu_blocks(xo).gpu_lanes(xi);
    acc.compute_at(out, xo).store_in(MemoryType::Register).gpu_lanes(x);
    acc.update().reorder(x, r).gpu_lanes(x);
    stage.compute_at(acc, r).store_in(MemoryType::GPUShared).gpu_lanes(x);
    return out;
}

bool test_gpu_lanes_barriers_codegen() {
    const Target metal_target("arm-64-macos-metal");
    const Target cuda_target("x86-64-linux-cuda-cuda_capability_70");
    const int shared_mask = CodeGen_GPU_Dev::MemoryFenceType::Shared;

    // 1. Single-SIMD-group/warp shared-memory staging inside a serial loop
    // must get both the RAW barrier and the loop-end WAR barrier, both with a
    // shared memory fence (not mem_flags::mem_none).
    for (const Target &t : {metal_target, cuda_target}) {
        Buffer<int> in(32 * 8);
        Func out = make_lane_shared_loop(in, 8);
        out.add_custom_lowering_pass(new CheckBarrierCount(2, shared_mask));
        Module m = out.compile_to_module({in}, "lane_shared_loop", t);

        FindGPUSource finder;
        for (const auto &lf : m.functions()) {
            lf.body.accept(&finder);
        }
        if (t.has_feature(Target::Metal)) {
            const size_t n = count_occurrences(finder.source, "threadgroup_barrier(mem_flags::mem_threadgroup);");
            if (n != 2) {
                printf("Expected 2 threadgroup_barrier(mem_flags::mem_threadgroup) calls in Metal source, found %zu:\n%s\n",
                       n, finder.source.c_str());
                return false;
            }
            if (finder.source.find("mem_flags::mem_none") != std::string::npos) {
                printf("Unexpected mem_flags::mem_none in Metal source:\n%s\n", finder.source.c_str());
                return false;
            }
        } else {
            const size_t n = count_occurrences(finder.source, "bar.sync");
            if (n != 2) {
                printf("Expected 2 bar.sync instructions in PTX source, found %zu:\n%s\n",
                       n, finder.source.c_str());
                return false;
            }
        }
    }

    // 2. A gpu_lanes-only kernel that communicates purely through registers /
    // warp shuffles must still emit zero barriers.
    for (const Target &t : {metal_target, cuda_target}) {
        Var x("x"), xo("xo"), xi("xi");
        Func f("f"), g("g");
        f(x) = x * 3 + 1;
        g(x) = f(x) + f((x / 32) * 32 + ((x + 1) % 32));

        g.bound(x, 0, 128).split(x, xo, xi, 32).gpu_blocks(xo).gpu_lanes(xi);
        f.compute_at(g, xo).store_in(MemoryType::Register).gpu_lanes(x);
        g.add_custom_lowering_pass(new CheckBarrierCount(0));
        g.compile_to_module({}, "lane_register_only", t);
    }

    return true;
}

int main(int argc, char **argv) {
    if (!test_gpu_lanes_barriers_codegen()) {
        printf("Failed!\n");
        return 1;
    }

    Target target = get_jit_target_from_environment();
    if (!target.has_gpu_feature()) {
        printf("[SKIP] No GPU target enabled.\n");
        return 0;
    }

    {
        Func f;
        Var x, y;

        // Construct a Func with lots of potential race conditions, and
        // then run it in thread blocks on the gpu.

        f(x, y) = x + 100 * y;

        const int passes = 10;
        for (int i = 0; i < passes; i++) {
            RDom rx(0, 10);
            // Flip each row, using spots 10-19 as temporary storage
            f(rx + 10, y) = f(9 - rx, y);
            f(rx, y) = f(rx + 10, y);
            // Flip each column the same way
            RDom ry(0, 8);
            f(x, ry + 8) = f(x, 7 - ry);
            f(x, ry) = f(x, ry + 8);
        }

        Func g;
        g(x, y) = f(0, 0) + f(9, 7);

        Var xi, yi;
        g.gpu_tile(x, y, xi, yi, 16, 8);
        f.compute_at(g, x);

        for (int i = 0; i < passes; i++) {
            f.update(i * 4 + 0).gpu_threads(y);
            f.update(i * 4 + 1).gpu_threads(y);
            f.update(i * 4 + 2).gpu_threads(x);
            f.update(i * 4 + 3).gpu_threads(x);
        }

        Buffer<int> out = g.realize({100, 100});
        for (int y = 0; y < out.height(); y++) {
            for (int x = 0; x < out.width(); x++) {
                int correct = 7 * 100 + 9;
                if (out(x, y) != correct) {
                    printf("out(%d, %d) = %d instead of %d\n",
                           x, y, out(x, y), correct);
                    return 1;
                }
            }
        }
    }

    {
        // Construct a Func with undef stages, then run it in thread
        // blocks and make sure the right number of syncthreads are
        // added.

        Func f;
        Var x, y;
        f(x, y) = 0;
        f(x, y) += undef<int>();
        f(x, y) += x + 100 * y;
        // This next line is dubious, because it entirely masks the
        // effect of the previous definition. If you add an undefined
        // value to the previous def, then Halide can evaluate this to
        // whatever it likes. Currently we'll just elide this update
        // definition.
        f(x, y) += undef<int>();
        f(x, y) += y * 100 + x;

        Func g;
        g(x, y) = f(0, 0) + f(7, 7);

        Var xi, yi;
        g.gpu_tile(x, y, xi, yi, 8, 8);
        f.compute_at(g, x);

        f.gpu_threads(x, y);
        f.update(0).gpu_threads(x, y);
        f.update(1).gpu_threads(x, y);
        f.update(2).gpu_threads(x, y);

        // There should be three thread barriers: one after the initial
        // pure definition, one in between the
        // non-undef definitions, and one between f and g.
        g.add_custom_lowering_pass(new CheckBarrierCount(3));

        Buffer<int> out = g.realize({100, 100});
    }

    if (target.has_feature(Target::Metal) ||
        target.get_cuda_capability_lower_bound() >= 50) {
        const int iters = 32;
        const int blocks = 16;
        Buffer<int> in(32 * iters);
        for (int i = 0; i < in.width(); i++) {
            in(i) = (i * 13 + 7) % 97;
        }

        Func out = make_lane_shared_loop(in, iters);
        Buffer<int> result = out.realize({32 * blocks});
        for (int x = 0; x < result.width(); x++) {
            int expected = 0;
            for (int r = 0; r < iters; r++) {
                expected += in(r * 32 + ((x % 32 + 17) % 32));
            }
            if (result(x) != expected) {
                printf("lane_shared_loop(%d) = %d instead of %d\n", x, result(x), expected);
                return 1;
            }
        }
    }

    printf("Success!\n");
    return 0;
}
