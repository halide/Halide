#include "Halide.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace Halide;
using namespace Halide::Internal;

// Verify that CUDA/PTX codegen emits device-scoped (`.gpu`) atomics rather than
// system-scoped (`.sys`) atomics across atomic RMW, CAS loops (atomic load +
// cmpxchg), non-recursive atomic stores, and shared-memory atomics, and compiles
// cleanly for older SM targets (including the default sm_20) without system
// scope instructions. This cross-compiles to PTX and does not need a GPU.

namespace {

class FindPTXSource : public IRVisitor {
    using IRVisitor::visit;

    void visit(const Variable *op) override {
        if (op->image.defined() && op->image.name() == "cuda_gpu_source_kernels") {
            const char *data = (const char *)op->image.data();
            const size_t n = op->image.number_of_elements();
            for (size_t i = 0; i < n; i++) {
                if (data[i] != '\0') {
                    source.push_back(data[i]);
                }
            }
        }
    }

public:
    std::string source;
};

std::string compile_ptx(Func f, const std::vector<Argument> &args, const std::string &name, const Target &t) {
    Module m = f.compile_to_module(args, name, t);
    FindPTXSource finder;
    for (const auto &lf : m.functions()) {
        lf.body.accept(&finder);
    }
    return finder.source;
}

bool check_ptx(const std::string &name,
               const std::string &ptx,
               const std::vector<std::vector<std::string>> &required_any_of,
               const std::vector<std::string> &forbidden) {
    if (ptx.empty()) {
        printf("FAIL (%s): failed to extract CUDA PTX source\n", name.c_str());
        return false;
    }
    for (const auto &alternatives : required_any_of) {
        bool matched = false;
        for (const auto &pat : alternatives) {
            if (ptx.find(pat) != std::string::npos) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            printf("FAIL (%s): expected one of {", name.c_str());
            for (size_t i = 0; i < alternatives.size(); i++) {
                printf("%s'%s'", i ? ", " : "", alternatives[i].c_str());
            }
            printf("} in PTX:\n%s\n", ptx.c_str());
            return false;
        }
    }
    for (const auto &pat : forbidden) {
        if (ptx.find(pat) != std::string::npos) {
            printf("FAIL (%s): unexpectedly found '%s' in PTX:\n%s\n", name.c_str(), pat.c_str(), ptx.c_str());
            return false;
        }
    }
    return true;
}

std::string build_atomic_add_i32(const Target &t) {
    Var x("x");
    RDom r(0, 1024, "r");
    RVar ro("ro"), ri("ri");
    Func hist("hist");
    hist(x) = 0;
    hist(r % 13) += 1;
    hist.compute_root();
    hist.update()
        .atomic()
        .split(r, ro, ri, 32)
        .gpu_blocks(ro, DeviceAPI::CUDA)
        .gpu_threads(ri, DeviceAPI::CUDA);
    return compile_ptx(hist, {}, "cuda_atomic_add_i32", t);
}

std::string build_atomic_add_f32(const Target &t) {
    Var x("x");
    RDom r(0, 1024, "r");
    RVar ro("ro"), ri("ri");
    Func hist("hist");
    hist(x) = 0.0f;
    hist(r % 13) += 1.0f;
    hist.compute_root();
    hist.update()
        .atomic(true /*override_associativity_test*/)
        .split(r, ro, ri, 32)
        .gpu_blocks(ro, DeviceAPI::CUDA)
        .gpu_threads(ri, DeviceAPI::CUDA);
    return compile_ptx(hist, {}, "cuda_atomic_add_f32", t);
}

std::string build_atomic_add_vec4_i32(const Target &t) {
    ImageParam in(Int(32), 1, "in");
    Var x("x");
    RDom r(0, 1024, "r");
    RVar ro("ro"), ri("ri"), rio("rio"), rii("rii");
    Func hist("hist");
    hist(x) = 0;
    hist(r) += in(r);
    hist.compute_root();
    hist.update()
        .atomic()
        .split(r, ro, ri, 32)
        .split(ri, rio, rii, 4)
        .gpu_blocks(ro, DeviceAPI::CUDA)
        .gpu_threads(rio, DeviceAPI::CUDA)
        .vectorize(rii);
    return compile_ptx(hist, {in}, "cuda_atomic_add_vec4_i32", t);
}

std::string build_atomic_cas_i32(const Target &t) {
    ImageParam in(Int(32), 1, "in");
    Var x("x");
    RDom r(0, 1024, "r");
    RVar ro("ro"), ri("ri");
    Func hist("hist");
    hist(x) = 1;
    hist(r % 13) = hist(r % 13) * in(r);
    hist.compute_root();
    hist.update()
        .atomic(true /*override_associativity_test*/)
        .split(r, ro, ri, 32)
        .gpu_blocks(ro, DeviceAPI::CUDA)
        .gpu_threads(ri, DeviceAPI::CUDA);
    return compile_ptx(hist, {in}, "cuda_atomic_cas_i32", t);
}

std::string build_atomic_store_i32(const Target &t) {
    ImageParam in(Int(32), 1, "in");
    Var x("x");
    RDom r(0, 1024, "r");
    RVar ro("ro"), ri("ri");
    Func hist("hist");
    hist(x) = 0;
    hist(r % 13) = in(r);
    hist.compute_root();
    hist.update()
        .atomic(true /*override_associativity_test*/)
        .split(r, ro, ri, 32)
        .gpu_blocks(ro, DeviceAPI::CUDA)
        .gpu_threads(ri, DeviceAPI::CUDA);
    return compile_ptx(hist, {in}, "cuda_atomic_store_i32", t);
}

std::string build_shared_atomic_add_i32(const Target &t) {
    Var x("x"), y("y"), bin("bin"), bx("bx"), by("by");
    RDom r(0, 256, 0, 128, "r");

    Func im("im");
    im(x, y) = (x * 3 + y * y) % 13;

    Func hist("hist");
    hist(bin) = 0;
    hist(im(r.x, r.y)) += 1;

    RVar rxo("rxo"), ryo("ryo"), rxi("rxi"), ryi("ryi");
    Func block = hist.update()
                     .tile(r.x, r.y, rxo, ryo, rxi, ryi, 16, 16)
                     .rfactor({{rxo, bx}, {ryo, by}});

    hist.compute_root()
        .gpu_single_thread(DeviceAPI::CUDA)
        .update()
        .atomic()
        .reorder(bin, rxo, ryo)
        .gpu_blocks(rxo, ryo, DeviceAPI::CUDA)
        .gpu_threads(bin, DeviceAPI::CUDA);
    block.compute_at(hist, rxo)
        .gpu_threads(bin, DeviceAPI::CUDA)
        .update()
        .atomic()
        .gpu_threads(rxi, ryi, DeviceAPI::CUDA);

    return compile_ptx(hist, {}, "cuda_shared_atomic_add_i32", t);
}

}  // namespace

int main(int argc, char **argv) {
    const Target sm20 = Target("x86-64-linux-cuda")
                            .with_feature(Target::NoAsserts)
                            .with_feature(Target::NoRuntime)
                            .with_feature(Target::NoBoundsQuery);
    if (!sm20.supported()) {
        printf("[SKIP] NVPTX backend is not enabled.\n");
        return 0;
    }

    const Target sm61 = sm20.with_feature(Target::CUDACapability61);
    const Target sm80 = sm20.with_feature(Target::CUDACapability80);

    bool ok = true;

    // Default sm_20 target: plain atomics with no .sys scope qualifier.
    // LLVM 24+ expands atomicrmw fadd into a CAS loop when subnormals/NaNs are
    // not excluded, so accept either native fadd or a CAS loop.
    ok &= check_ptx("sm20_add_i32", build_atomic_add_i32(sm20), {{"atom.global.add."}}, {".sys."});
    ok &= check_ptx("sm20_add_f32", build_atomic_add_f32(sm20),
                    {{"atom.global.add.f32", "atom.global.cas.b32"}}, {".sys."});
    ok &= check_ptx("sm20_cas_i32", build_atomic_cas_i32(sm20), {{"atom.global.cas."}}, {".sys."});
    ok &= check_ptx("sm20_store_i32", build_atomic_store_i32(sm20), {{"st.volatile.global."}}, {".sys."});
    ok &= check_ptx("sm20_shared_add_i32", build_shared_atomic_add_i32(sm20), {{"atom.shared.add."}}, {".sys."});

    // sm_61 (Pascal, PTX 5.0): device-scoped atomics use `.gpu` (LLVM 22 still
    // lowers atomicrmw add/fadd to unscoped `atom.<space>.add`, which is
    // implicitly GPU-scoped in PTX).
    ok &= check_ptx("sm61_add_i32", build_atomic_add_i32(sm61),
                    {{"atom.gpu.global.add.", "atom.global.add."}}, {".sys."});
    ok &= check_ptx("sm61_add_f32", build_atomic_add_f32(sm61),
                    {{"atom.gpu.global.add.f32", "atom.global.add.f32", "atom.gpu.global.cas.b32"}}, {".sys."});
    ok &= check_ptx("sm61_cas_i32", build_atomic_cas_i32(sm61), {{"atom.gpu.global.cas."}}, {".sys."});
    ok &= check_ptx("sm61_shared_add_i32", build_shared_atomic_add_i32(sm61),
                    {{"atom.gpu.shared.add.", "atom.shared.add."}}, {".sys."});

    // sm_80 (Ampere, PTX 7.0): relaxed device-scoped atomics, loads, and stores.
    ok &= check_ptx("sm80_add_i32", build_atomic_add_i32(sm80),
                    {{"atom.relaxed.gpu.global.add.", "atom.global.add."}}, {".sys."});
    ok &= check_ptx("sm80_add_f32", build_atomic_add_f32(sm80),
                    {{"atom.relaxed.gpu.global.add.f32", "atom.global.add.f32", "atom.relaxed.gpu.global.cas.b32"}},
                    {".sys."});
    ok &= check_ptx("sm80_add_vec4_i32", build_atomic_add_vec4_i32(sm80),
                    {{"atom.relaxed.gpu.global.add.", "atom.global.add."}}, {".sys."});
    ok &= check_ptx("sm80_cas_i32", build_atomic_cas_i32(sm80),
                    {{"ld.relaxed.gpu.global."}, {"atom.relaxed.gpu.global.cas."}}, {".sys."});
    ok &= check_ptx("sm80_store_i32", build_atomic_store_i32(sm80), {{"st.relaxed.gpu.global."}}, {".sys."});
    ok &= check_ptx("sm80_shared_add_i32", build_shared_atomic_add_i32(sm80),
                    {{"atom.relaxed.gpu.shared.add.", "atom.shared.add."}}, {".sys."});

    if (!ok) {
        return 1;
    }

    printf("Success!\n");
    return 0;
}
