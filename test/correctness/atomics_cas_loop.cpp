#include "Halide.h"
#include "halide_test_dirs.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Halide;

// An atomic update that can't be done as a single atomic read-modify-write is
// done as a compare-and-swap loop. The new value must be computed from the
// value the cmpxchg compares against, so the loop must not contain any other
// (non-atomic) load of the location being updated. This test checks the
// generated code and runtime behavior for the active JIT target (CPU LLVM,
// OpenCL, D3D12Compute, CUDA/PTX, or Vulkan), as well as ClampUnsafeAccesses
// and AddAtomicMutex.

namespace {

std::string read_file(const std::string &path) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

class FindGPUSource : public Internal::IRVisitor {
    using Internal::IRVisitor::visit;

    std::string buffer_name;

    void visit(const Internal::Variable *op) override {
        if (op->image.defined() && op->image.name() == buffer_name) {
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
    explicit FindGPUSource(const std::string &api_name)
        : buffer_name(api_name + "_gpu_source_kernels") {
    }

    std::string source;
};

std::string compile_gpu_source(Func f,
                               const std::vector<Argument> &args,
                               const std::string &fn_name,
                               const Target &target,
                               const std::string &api_name) {
    Module m = f.compile_to_module(args, fn_name, target);
    FindGPUSource finder(api_name);
    for (const auto &lf : m.functions()) {
        lf.body.accept(&finder);
    }
    return finder.source;
}

// Returns the number of basic blocks containing a cmpxchg, or -1 if any
// cmpxchg block contains a load.
int check_cas_loops(const std::string &name, const std::string &path) {
    std::ifstream in(path);
    std::string line;
    std::vector<std::string> block;
    int cas_blocks = 0;
    bool ok = true;
    auto finish_block = [&]() {
        bool has_cmpxchg = false;
        for (const auto &l : block) {
            has_cmpxchg |= l.find(" cmpxchg ") != std::string::npos;
        }
        if (has_cmpxchg) {
            cas_blocks++;
            for (const auto &l : block) {
                if (l.find(" = load ") != std::string::npos) {
                    printf("%s: load in a compare-and-swap loop:\n", name.c_str());
                    for (const auto &b : block) {
                        printf("  %s\n", b.c_str());
                    }
                    ok = false;
                    break;
                }
            }
        }
        block.clear();
    };
    while (std::getline(in, line)) {
        // Instructions are indented; anything else (a label, a function
        // definition, a closing brace) ends the current basic block.
        if (line.empty() || line[0] != ' ') {
            finish_block();
        }
        block.push_back(line);
    }
    finish_block();
    return ok ? cas_blocks : -1;
}

bool check_opencl_cas(const std::string &name,
                      const std::string &src,
                      const std::string &expected_cmpxchg) {
    if (src.empty()) {
        printf("%s: failed to extract OpenCL kernel source\n", name.c_str());
        return false;
    }
    if (src.find(expected_cmpxchg + "(") == std::string::npos) {
        printf("%s: expected %s in OpenCL kernel:\n%s\n",
               name.c_str(), expected_cmpxchg.c_str(), src.c_str());
        return false;
    }
    // Check lines inside `for (;;)` loop: any `_hist` array reference must be
    // inside an atomic cmpxchg call, never a plain load.
    if (src.find("_old_val") != std::string::npos &&
        src.find(" _old_val = ") == std::string::npos) {
        printf("%s: undeclared _old_val reference in OpenCL kernel:\n%s\n",
               name.c_str(), src.c_str());
        return false;
    }
    std::istringstream in(src);
    std::string line;
    bool in_loop = false;
    int brace_depth = 0;
    int loop_count = 0;
    bool saw_feedback = false;
    while (std::getline(in, line)) {
        if (!in_loop && line.find("for (;;)") != std::string::npos) {
            in_loop = true;
            brace_depth = 1;
            loop_count++;
            continue;
        }
        if (in_loop) {
            for (char c : line) {
                if (c == '{') brace_depth++;
                if (c == '}') brace_depth--;
            }
            if (line.find("_hist") != std::string::npos &&
                line.find("[") != std::string::npos &&
                line.find(expected_cmpxchg + "(") == std::string::npos) {
                printf("%s: non-atomic buffer load inside OpenCL CAS loop:\n  %s\nFull kernel:\n%s\n",
                       name.c_str(), line.c_str(), src.c_str());
                return false;
            }
            if (line.find("old_val = prev_val") != std::string::npos ||
                line.find("old_bits = prev_bits") != std::string::npos) {
                saw_feedback = true;
            }
            if (brace_depth <= 0) {
                in_loop = false;
            }
        }
    }
    if (loop_count == 0 || !saw_feedback) {
        printf("%s: missing expected OpenCL CAS loop or cmpxchg feedback:\n%s\n",
               name.c_str(), src.c_str());
        return false;
    }
    return true;
}

bool check_d3d12_cas(const std::string &name,
                     const std::string &src,
                     const std::string &expected_interlocked) {
    if (src.empty()) {
        printf("%s: failed to extract D3D12Compute HLSL kernel source\n", name.c_str());
        return false;
    }
    if (src.find('$') != std::string::npos) {
        printf("%s: invalid '$' character in D3D12Compute HLSL identifier:\n%s\n",
               name.c_str(), src.c_str());
        return false;
    }
    if (src.find(expected_interlocked + "(") == std::string::npos) {
        printf("%s: expected %s in HLSL kernel:\n%s\n",
               name.c_str(), expected_interlocked.c_str(), src.c_str());
        return false;
    }
    // Check inside `do { ... } while`: any buffer indexing (`_hist[`) must be
    // inside the InterlockedCompareExchange* intrinsic, never a plain load.
    std::istringstream in(src);
    std::string line;
    bool in_loop = false;
    int brace_depth = 0;
    int loop_count = 0;
    bool saw_old_update = false;
    while (std::getline(in, line)) {
        if (!in_loop && line.find("do {") != std::string::npos) {
            in_loop = true;
            brace_depth = 1;
            loop_count++;
            continue;
        }
        if (in_loop) {
            for (char c : line) {
                if (c == '{') brace_depth++;
                if (c == '}') brace_depth--;
            }
            auto line_indexes_hist = [&]() -> bool {
                size_t pos = 0;
                while ((pos = line.find('[', pos)) != std::string::npos) {
                    size_t start = pos;
                    while (start > 0 && (std::isalnum(static_cast<unsigned char>(line[start - 1])) || line[start - 1] == '_')) {
                        start--;
                    }
                    std::string ident = line.substr(start, pos - start);
                    if (ident.size() >= 5 && ident.compare(ident.size() - 5, 5, "_hist") == 0) {
                        return true;
                    }
                    size_t h = ident.rfind("_hist__");
                    if (h != std::string::npos && h + 7 < ident.size()) {
                        bool all_digits = true;
                        for (size_t k = h + 7; k < ident.size(); k++) {
                            all_digits &= std::isdigit(static_cast<unsigned char>(ident[k])) != 0;
                        }
                        if (all_digits) {
                            return true;
                        }
                    }
                    pos++;
                }
                return false;
            };
            if (line_indexes_hist() &&
                line.find(expected_interlocked + "(") == std::string::npos) {
                printf("%s: non-atomic buffer load inside HLSL CAS loop:\n  %s\nFull kernel:\n%s\n",
                       name.c_str(), line.c_str(), src.c_str());
                return false;
            }
            if (line.find("_old") != std::string::npos &&
                line.find("= ") != std::string::npos &&
                line.find("_orig") != std::string::npos) {
                saw_old_update = true;
            }
            if (brace_depth <= 0) {
                in_loop = false;
            }
        }
    }
    if (loop_count == 0 || !saw_old_update) {
        printf("%s: missing expected HLSL CAS loop or old=orig feedback:\n%s\n",
               name.c_str(), src.c_str());
        return false;
    }
    return true;
}

std::string ptx_opcode(const std::string &line) {
    const std::string code = line.substr(0, line.find("//"));
    size_t pos = 0;
    auto read_token = [&]() -> std::string {
        while (pos < code.size() && std::isspace(static_cast<unsigned char>(code[pos]))) {
            pos++;
        }
        size_t start = pos;
        while (pos < code.size() && !std::isspace(static_cast<unsigned char>(code[pos]))) {
            pos++;
        }
        return code.substr(start, pos - start);
    };
    std::string tok = read_token();
    if (!tok.empty() && tok[0] == '@') {
        tok = read_token();
    }
    return tok;
}

bool is_ptx_global_cas(const std::string &opcode) {
    // SM < 70 emits `atom.global.cas.<type>`; SM >= 70 includes memory-ordering
    // and scope qualifiers, e.g. `atom.relaxed.sys.global.cas.<type>`.
    return opcode.compare(0, 5, "atom.") == 0 &&
           opcode.find(".global.cas.") != std::string::npos;
}

bool is_ptx_global_load(const std::string &opcode) {
    return opcode.compare(0, 3, "ld.") == 0 &&
           opcode.find(".global.") != std::string::npos;
}

bool check_cuda_cas(const std::string &name,
                    const std::string &ptx,
                    int min_cas_count,
                    bool allow_other_buffer_loads = false) {
    if (ptx.empty()) {
        printf("%s: failed to extract CUDA PTX kernel source\n", name.c_str());
        return false;
    }
    int cas_count = 0;
    std::vector<std::string> cas_ptrs;
    {
        std::istringstream scan(ptx);
        std::string scan_line;
        while (std::getline(scan, scan_line)) {
            if (is_ptx_global_cas(ptx_opcode(scan_line))) {
                cas_count++;
                if (allow_other_buffer_loads) {
                    size_t lb = scan_line.find('[');
                    size_t rb = scan_line.find(']', lb == std::string::npos ? 0 : lb);
                    if (lb != std::string::npos && rb != std::string::npos) {
                        cas_ptrs.push_back(scan_line.substr(lb, rb - lb + 1));
                    }
                }
            }
        }
    }
    if (cas_count < min_cas_count) {
        printf("%s: expected >= %d global CAS instructions, found %d in PTX:\n%s\n",
               name.c_str(), min_cas_count, cas_count, ptx.c_str());
        return false;
    }
    std::istringstream in(ptx);
    std::string line;
    bool in_cas = false;
    while (std::getline(in, line)) {
        if (line.find("%casloop.start") != std::string::npos) {
            in_cas = true;
            continue;
        }
        if (line.find("%casloop.end") != std::string::npos) {
            in_cas = false;
            continue;
        }
        if (in_cas && is_ptx_global_load(ptx_opcode(line))) {
            bool is_cas_ptr = !allow_other_buffer_loads;
            for (const auto &ptr : cas_ptrs) {
                if (line.find(ptr) != std::string::npos) {
                    is_cas_ptr = true;
                    break;
                }
            }
            if (is_cas_ptr) {
                printf("%s: global load of CAS address inside CUDA PTX CAS loop:\n  %s\nFull PTX:\n%s\n",
                       name.c_str(), line.c_str(), ptx.c_str());
                return false;
            }
        }
    }
    return true;
}

// Returns the SPIR-V binary of each kernel in the Vulkan module embedded in
// the compiled pipeline. See CodeGen_Vulkan_Dev::encode_module() for the
// layout: a header with the kernel count, and the size and entry point name
// of each kernel, followed by each kernel's binding preamble and SPIR-V.
std::vector<std::vector<uint32_t>> compile_spirv_kernels(Func f,
                                                         const std::vector<Argument> &args,
                                                         const std::string &fn_name,
                                                         const Target &target) {
    std::vector<char> bytes;
    Module m = f.compile_to_module(args, fn_name, target);
    for (const auto &lf : m.functions()) {
        Internal::visit_with(lf.body, [&](auto *self, const Internal::Variable *op) {
            if (op->image.defined() && op->image.name() == "vulkan_gpu_source_kernels") {
                const char *data = (const char *)op->image.data();
                bytes.assign(data, data + op->image.size_in_bytes());
            }
        });
    }
    std::vector<uint32_t> words(bytes.size() / sizeof(uint32_t));
    memcpy(words.data(), bytes.data(), words.size() * sizeof(uint32_t));

    std::vector<std::vector<uint32_t>> kernels;
    if (words.empty()) {
        return kernels;
    }
    size_t w = 0;
    const uint32_t kernel_count = words[w++];
    std::vector<uint32_t> kernel_bytes;
    for (uint32_t i = 0; i < kernel_count && w + 2 <= words.size(); i++) {
        kernel_bytes.push_back(words[w++]);
        w += words[w] + 1;  // Skip the entry point name
    }
    for (uint32_t size : kernel_bytes) {
        const size_t end = w + size / sizeof(uint32_t);
        if (end > words.size()) {
            break;
        }
        const size_t spirv_begin = w + words[w];  // Skip the binding preamble
        kernels.emplace_back(words.begin() + spirv_begin, words.begin() + end);
        w = end;
    }
    return kernels;
}

// Check that no kernel performs a plain (non-atomic) load through a pointer
// into the buffer that one of its compare-and-swap instructions updates, and
// that there are at least min_cas_count compare-and-swap instructions.
bool check_vulkan_cas(const std::string &name,
                      const std::vector<std::vector<uint32_t>> &kernels,
                      int min_cas_count) {
    // SPIR-V opcodes (see the SPIR-V specification).
    constexpr uint32_t OpLoad = 61, OpAccessChain = 65, OpInBoundsAccessChain = 66,
                       OpPtrAccessChain = 67, OpAtomicCompareExchange = 230;
    constexpr uint32_t SpvMagicNumber = 0x07230203;

    if (kernels.empty()) {
        printf("%s: failed to extract Vulkan SPIR-V kernels\n", name.c_str());
        return false;
    }
    int cas_count = 0;
    for (const auto &spirv : kernels) {
        if (spirv.size() < 5 || spirv[0] != SpvMagicNumber) {
            printf("%s: malformed SPIR-V kernel\n", name.c_str());
            return false;
        }
        // Walk the instructions, recording the base of each access chain,
        // the pointers that are compare-and-swapped, and the pointers that
        // are loaded.
        std::map<uint32_t, uint32_t> chain_base;
        std::vector<uint32_t> cas_ptrs, load_ptrs;
        for (size_t i = 5; i < spirv.size();) {
            const uint32_t length = spirv[i] >> 16;
            const uint32_t opcode = spirv[i] & 0xffff;
            if (length == 0 || i + length > spirv.size()) {
                printf("%s: malformed SPIR-V instruction\n", name.c_str());
                return false;
            }
            if ((opcode == OpAccessChain || opcode == OpInBoundsAccessChain || opcode == OpPtrAccessChain) && length >= 4) {
                chain_base[spirv[i + 2]] = spirv[i + 3];
            } else if (opcode == OpAtomicCompareExchange && length >= 4) {
                cas_ptrs.push_back(spirv[i + 3]);
            } else if (opcode == OpLoad && length >= 4) {
                load_ptrs.push_back(spirv[i + 3]);
            }
            i += length;
        }
        auto root = [&](uint32_t id) {
            for (auto it = chain_base.find(id); it != chain_base.end(); it = chain_base.find(id)) {
                id = it->second;
            }
            return id;
        };
        std::set<uint32_t> cas_roots;
        for (uint32_t ptr : cas_ptrs) {
            cas_roots.insert(root(ptr));
        }
        cas_count += (int)cas_ptrs.size();
        for (uint32_t ptr : load_ptrs) {
            if (cas_roots.count(root(ptr))) {
                printf("%s: plain OpLoad (pointer %%%u) from a buffer updated by OpAtomicCompareExchange\n",
                       name.c_str(), ptr);
                return false;
            }
        }
    }
    if (cas_count < min_cas_count) {
        printf("%s: expected >= %d OpAtomicCompareExchange instructions, found %d\n",
               name.c_str(), min_cas_count, cas_count);
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    const Target jit_target = get_jit_target_from_environment();
    if (jit_target.arch == Target::WebAssembly ||
        jit_target.arch == Target::Hexagon ||
        jit_target.features_any_of({Target::HVX, Target::HVX_v62, Target::HVX_v65, Target::HVX_v66, Target::HVX_v68, Target::HexagonDma})) {
        printf("[SKIP] Target %s does not support atomics.\n", jit_target.to_string().c_str());
        return 0;
    }

    const Target compile_target = jit_target
                                      .with_feature(Target::NoAsserts)
                                      .with_feature(Target::NoRuntime)
                                      .with_feature(Target::NoBoundsQuery);

    const int hist_size = 7;
    bool ran_any = false;
    bool ok = true;

    // CPU LLVM CAS loop, ClampUnsafeAccesses, and runtime correctness checks.
    if (!jit_target.has_gpu_feature()) {
        ran_any = true;
        const std::string dir = Internal::get_test_tmp_dir();

        // 1. Host LLVM CAS loop checks.
        for (int i = 0; i < 4; i++) {
            Func hist("hist");
            Var x("x");
            RDom r(0, 1000, "r");
            Expr idx = r % hist_size;
            std::string name;
            int vector_width = 1;
            int min_cas_blocks = 1;
            bool check_no_mutex = false;
            switch (i) {
            case 0:
                // Use a non-constant Expr of r so VectorizeLoops lifts it and
                // emits an 8-wide vectorized atomic Store rather than scalarizing.
                name = "mul_u32_vectorized_ramp";
                hist(x) = cast<uint32_t>(1);
                hist(r) = hist(r) * cast<uint32_t>(r | 1);
                vector_width = 8;
                min_cas_blocks = 8;
                break;
            case 1:
                name = "min_f16";
                hist(x) = cast<float16_t>(0);
                hist(idx) = min(hist(idx) + cast<float16_t>(1), cast<float16_t>(100));
                break;
            case 2:
                // Repeated self-load introduces an internal Let inside Store::value.
                // AddAtomicMutex must not force a mutex lock for this.
                name = "repeated_self_load";
                hist(x) = 1;
                hist(idx) = select(idx == 0, hist(idx) * 2, hist(idx) + 1);
                check_no_mutex = true;
                break;
            case 3:
                // Conditional self-load with a syntactically distinct index:
                // hist(0) is only used when idx == 0, so it must reuse the
                // compared value directly without reloading inside the CAS loop.
                name = "conditional_alias";
                hist(x) = 1;
                hist(idx) = select(idx == 0, hist(0) * 2, hist(idx) + 1);
                check_no_mutex = true;
                break;
            }

            if (vector_width > 1) {
                RVar ro("ro"), ri("ri");
                hist.update()
                    .atomic(true /*override_associativity_test*/)
                    .split(r, ro, ri, vector_width)
                    .parallel(ro)
                    .vectorize(ri);
            } else {
                hist.update()
                    .atomic(true /*override_associativity_test*/)
                    .parallel(r);
            }

            const std::string ll = dir + "atomics_cas_loop_" + name + ".ll";
            hist.compile_to_llvm_assembly(ll, {}, "atomics_cas_loop_" + name, compile_target);
            Internal::assert_file_exists(ll);

            int cas_blocks = check_cas_loops(name, ll);
            if (cas_blocks < min_cas_blocks) {
                if (cas_blocks >= 0) {
                    printf("%s: expected >= %d compare-and-swap loop(s), found %d in %s\n",
                           name.c_str(), min_cas_blocks, cas_blocks, ll.c_str());
                }
                ok = false;
            }
            if (check_no_mutex) {
                std::string contents = read_file(ll);
                if (contents.find("halide_mutex_array_lock") != std::string::npos) {
                    printf("%s: unexpectedly emitted mutex lock in %s\n", name.c_str(), ll.c_str());
                    ok = false;
                }
            }
        }

        // 2. ClampUnsafeAccesses must clamp Provide::args symmetrically with
        // Call::args so an atomic += indexed by a compute_root producer stays on
        // the native atomicrmw add fast path instead of falling back to a CAS loop.
        {
            Func producer("producer"), hist("hist");
            Var x("x");
            RDom r(0, 1000, "r");
            producer(x) = (x * x) % hist_size;
            hist(x) = 0;
            hist(producer(r)) += 1;
            producer.compute_root().parallel(x);
            hist.compute_root();
            hist.update().atomic(true /*override_associativity_test*/).parallel(r);

            const std::string ll = dir + "atomics_cas_loop_clamp_add.ll";
            hist.compile_to_llvm_assembly(ll, {}, "atomics_cas_loop_clamp_add", compile_target);
            Internal::assert_file_exists(ll);
            std::string contents = read_file(ll);
            if (contents.find("atomicrmw add") == std::string::npos ||
                contents.find(" cmpxchg ") != std::string::npos) {
                printf("clamp_add: expected atomicrmw add without cmpxchg in %s\n", ll.c_str());
                ok = false;
            }
        }

        // 3. Runtime correctness check for repeated self-load and conditional alias
        // CAS updates under parallel execution.
        {
            for (int mode = 0; mode < 2; mode++) {
                Func hist("hist_rt");
                Var x("x");
                RDom r(0, 100, "r");
                Expr idx = r % hist_size;
                hist(x) = 1;
                if (mode == 0) {
                    hist(idx) = select(idx == 0, hist(idx) * 2, hist(idx) + 1);
                } else {
                    hist(idx) = select(idx == 0, hist(0) * 2, hist(idx) + 1);
                }
                hist.compute_root();
                hist.update().atomic(true /*override_associativity_test*/).parallel(r);

                std::vector<int> expected(hist_size, 1);
                for (int i = 0; i < 100; i++) {
                    int k = i % hist_size;
                    if (k == 0) {
                        expected[0] *= 2;
                    } else {
                        expected[k] += 1;
                    }
                }
                for (int iter = 0; iter < 10; iter++) {
                    Buffer<int> out = hist.realize({hist_size}, jit_target);
                    for (int k = 0; k < hist_size; k++) {
                        if (out(k) != expected[k]) {
                            printf("runtime mode %d iter %d: out(%d) = %d, expected %d\n",
                                   mode, iter, k, out(k), expected[k]);
                            ok = false;
                        }
                    }
                }
            }
        }
    }

    // OpenCL CAS loop & atomic_add codegen checks (compile-only, no device required).
    if (jit_target.has_feature(Target::OpenCL) && compile_target.supported()) {
        ran_any = true;
        for (int i = 0; i < 4; i++) {
            Func hist("hist");
            Var x("x");
            RDom r(0, 1024, "r");
            RVar ro("ro"), ri("ri");
            Expr idx = r % hist_size;
            std::string name;
            Target t = compile_target;
            std::string expected_fn = "atomic_cmpxchg";
            std::vector<Argument> args;
            switch (i) {
            case 0:
                name = "opencl_cond_alias";
                hist(x) = 1;
                hist(idx) = select(idx == 0, hist(0) * 2, hist(idx) + 1);
                break;
            case 1:
                name = "opencl_cond_alias_f32";
                hist(x) = 1.0f;
                hist(idx) = select(idx == 0, hist(0) * 2.0f, hist(idx) + 1.0f);
                break;
            case 2: {
                name = "opencl_mul_u32";
                ImageParam in(UInt(32), 1, "in");
                args.push_back(in);
                hist(x) = cast<uint32_t>(1);
                hist(idx) = hist(idx) * in(clamp(cast<int>(hist(idx)), 0, hist_size - 1));
                break;
            }
            case 3:
                name = "opencl_max_f64";
                t = compile_target.with_feature(Target::CLAtomics64).with_feature(Target::CLDoubles);
                hist(x) = cast<double>(0);
                hist(idx) = max(hist(idx), cast<double>(r));
                expected_fn = "atom_cmpxchg";
                break;
            }
            if (!t.supported()) {
                continue;
            }
            hist.compute_root();
            hist.update()
                .atomic(true /*override_associativity_test*/)
                .split(r, ro, ri, 32)
                .gpu_blocks(ro, DeviceAPI::OpenCL)
                .gpu_threads(ri, DeviceAPI::OpenCL);

            std::string src = compile_gpu_source(hist, args, "atomics_cas_loop_" + name, t, "opencl");
            ok &= check_opencl_cas(name, src, expected_fn);
        }

        // Native atomic_add / atom_add paths in OpenCL.
        for (int i = 0; i < 2; i++) {
            Func hist("hist");
            Var x("x");
            RDom r(0, 1024, "r");
            RVar ro("ro"), ri("ri");
            Expr idx = r % hist_size;
            std::string name;
            Target t = compile_target;
            std::string expected_add;
            if (i == 0) {
                name = "opencl_add_i32";
                hist(x) = 0;
                hist(idx) += 1;
                expected_add = "atomic_add(&(";
            } else {
                name = "opencl_add_i64";
                t = compile_target.with_feature(Target::CLAtomics64);
                hist(x) = cast<int64_t>(0);
                hist(idx) += cast<int64_t>(1);
                expected_add = "atom_add(&(";
            }
            if (!t.supported()) {
                continue;
            }
            hist.compute_root();
            hist.update()
                .atomic(true /*override_associativity_test*/)
                .split(r, ro, ri, 32)
                .gpu_blocks(ro, DeviceAPI::OpenCL)
                .gpu_threads(ri, DeviceAPI::OpenCL);

            std::string src = compile_gpu_source(hist, {}, "atomics_cas_loop_" + name, t, "opencl");
            if (src.empty() ||
                src.find(expected_add) == std::string::npos ||
                src.find("cmpxchg") != std::string::npos) {
                printf("%s: expected %s without cmpxchg in OpenCL kernel:\n%s\n",
                       name.c_str(), expected_add.c_str(), src.c_str());
                ok = false;
            }
        }
    }

    // D3D12Compute CAS loop & exchange codegen checks (compile-only, no device required).
    if (jit_target.has_feature(Target::D3D12Compute) && compile_target.supported()) {
        ran_any = true;
        // Target::get_d3d12compute_capability_lower_bound() returns the lowest SM
        // feature set, so clear lower SM 6.x flags before requesting HLSL_SM66.
        Target d3d_sm66_target = compile_target;
        if (d3d_sm66_target.get_d3d12compute_capability_lower_bound() < 66) {
            d3d_sm66_target.set_features({Target::HLSL_SM60, Target::HLSL_SM61, Target::HLSL_SM62,
                                          Target::HLSL_SM63, Target::HLSL_SM64, Target::HLSL_SM65},
                                         false);
            d3d_sm66_target.set_feature(Target::HLSL_SM66);
        }

        for (int i = 0; i < 4; i++) {
            Func hist("hist");
            Var x("x");
            RDom r(0, 1024, "r");
            Expr idx = r % hist_size;
            std::string name;
            Target t = compile_target;
            std::string expected_fn = "InterlockedCompareExchange";
            std::vector<Argument> args;
            switch (i) {
            case 0:
                // Two CAS updates in the same module to verify unique_name
                // never emits invalid '$' characters in HLSL identifiers.
                name = "d3d12_two_cas";
                hist(x) = 0;
                hist(idx) = min(hist(idx) + 1, 100);
                hist(idx) = max(hist(idx) - 1, 0);
                break;
            case 1:
                name = "d3d12_add_f32";
                t = d3d_sm66_target;
                hist(x) = 0.0f;
                hist(idx) += 1.0f;
                expected_fn = "InterlockedCompareExchangeFloatBitwise";
                break;
            case 2:
                name = "d3d12_cond_alias";
                hist(x) = 1;
                hist(idx) = select(idx == 0, hist(0) * 2, hist(idx) + 1);
                break;
            case 3: {
                name = "d3d12_mul_in_i32";
                ImageParam in(Int(32), 1, "in");
                args.push_back(in);
                hist(x) = 1;
                hist(idx) = hist(idx) * in(clamp(hist(idx), 0, hist_size - 1));
                break;
            }
            }
            hist.compute_root();
            for (int u = 0; u < hist.num_update_definitions(); u++) {
                RVar uro("uro"), uri("uri");
                hist.update(u)
                    .atomic(true /*override_associativity_test*/)
                    .split(r, uro, uri, 32)
                    .gpu_blocks(uro, DeviceAPI::D3D12Compute)
                    .gpu_threads(uri, DeviceAPI::D3D12Compute);
            }

            std::string src = compile_gpu_source(hist, args, "atomics_cas_loop_" + name, t, "d3d12compute");
            ok &= check_d3d12_cas(name, src, expected_fn);
        }

        {
            const std::string name = "d3d12_exchange_i32";
            Func hist("hist");
            Var x("x");
            RDom r(0, 1024, "r");
            RVar ro("ro"), ri("ri");
            Expr idx = r % hist_size;
            ImageParam in(Int(32), 1, "in");
            hist(x) = 0;
            hist(idx) = in(r);
            hist.compute_root();
            hist.update()
                .atomic(true /*override_associativity_test*/)
                .split(r, ro, ri, 32)
                .gpu_blocks(ro, DeviceAPI::D3D12Compute)
                .gpu_threads(ri, DeviceAPI::D3D12Compute);

            std::string src = compile_gpu_source(hist, {in}, "atomics_cas_loop_" + name, compile_target, "d3d12compute");
            if (src.empty() ||
                src.find('$') != std::string::npos ||
                src.find("InterlockedExchange(") == std::string::npos ||
                src.find("InterlockedCompareExchange") != std::string::npos) {
                printf("%s: expected InterlockedExchange without '$' or CompareExchange in HLSL kernel:\n%s\n",
                       name.c_str(), src.c_str());
                ok = false;
            }
        }
    }

    // CUDA/PTX CAS loop codegen checks (compile-only, no device required).
    if (jit_target.has_feature(Target::CUDA) && compile_target.supported()) {
        ran_any = true;
        for (int i = 0; i < 2; i++) {
            Func hist("hist");
            Var x("x");
            RDom r(0, 1024, "r");
            RVar ro("ro"), ri("ri"), rio("rio"), rii("rii");
            std::string name;
            std::vector<Argument> args;
            int min_cas_count = 1;
            bool expect_other_load_in_cas = false;
            if (i == 0) {
                // 4-wide vectorized 32-bit atomic store must not be
                // rewritten into an unsupported i128 store on PTX.
                // Use a non-constant ImageParam so VectorizeLoops lifts it
                // and emits a 4-wide vectorized atomic Store.
                name = "cuda_mul_u32_vec4";
                ImageParam in(UInt(32), 1, "in");
                args.push_back(in);
                hist(x) = cast<uint32_t>(1);
                hist(r) = hist(r) * in(r);
                hist.compute_root();
                hist.update()
                    .atomic(true /*override_associativity_test*/)
                    .split(r, ro, ri, 32)
                    .split(ri, rio, rii, 4)
                    .gpu_blocks(ro, DeviceAPI::CUDA)
                    .gpu_threads(rio, DeviceAPI::CUDA)
                    .vectorize(rii);
                min_cas_count = 4;
            } else {
                name = "cuda_mul_in_i32";
                ImageParam in(Int(32), 1, "in");
                args.push_back(in);
                Expr idx = r % hist_size;
                hist(x) = 1;
                hist(idx) = hist(idx) * in(clamp(hist(idx), 0, hist_size - 1));
                hist.compute_root();
                hist.update()
                    .atomic(true /*override_associativity_test*/)
                    .split(r, ro, ri, 32)
                    .gpu_blocks(ro, DeviceAPI::CUDA)
                    .gpu_threads(ri, DeviceAPI::CUDA);
                expect_other_load_in_cas = true;
            }
            std::string ptx = compile_gpu_source(hist, args, "atomics_cas_loop_" + name, compile_target, "cuda");
            ok &= check_cuda_cas(name, ptx, min_cas_count, expect_other_load_in_cas);
            if (i == 0 && ptx.find("st.global.v4.") != std::string::npos) {
                printf("%s: unexpectedly emitted st.global.v4 in PTX:\n%s\n", name.c_str(), ptx.c_str());
                ok = false;
            }
        }
    }

    // Vulkan SPIR-V CAS loop checks (compile-only, no device required).
    if (jit_target.has_feature(Target::Vulkan) && compile_target.supported()) {
        ran_any = true;
        for (int i = 0; i < 4; i++) {
            Func hist("hist");
            Var x("x");
            RDom r(0, 1024, "r");
            RVar ro("ro"), ri("ri"), rio("rio"), rii("rii");
            Expr idx = r % hist_size;
            std::string name;
            std::vector<Argument> args;
            int min_cas_count = 1;
            bool vectorize = false;
            switch (i) {
            case 0:
                // A conditional self-load of a site that differs
                // syntactically from the store index must still read the
                // compared value.
                name = "vulkan_cond_alias";
                hist(x) = 1;
                hist(idx) = select(idx == 0, hist(0) * 2, hist(idx) + 1);
                break;
            case 1: {
                name = "vulkan_mul_in_i32";
                ImageParam in(Int(32), 1, "in");
                args.push_back(in);
                hist(x) = 1;
                hist(idx) = hist(idx) * in(clamp(hist(idx), 0, hist_size - 1));
                break;
            }
            case 2:
                name = "vulkan_add_f32";
                hist(x) = 0.0f;
                hist(idx) += 1.0f;
                break;
            case 3: {
                // Vector atomic stores are scalarized, one CAS loop per lane.
                name = "vulkan_mul_u32_vec4";
                ImageParam in(UInt(32), 1, "in");
                args.push_back(in);
                hist(x) = cast<uint32_t>(1);
                hist(r) = hist(r) * in(r);
                vectorize = true;
                min_cas_count = 4;
                break;
            }
            }
            hist.compute_root();
            if (vectorize) {
                hist.update()
                    .atomic(true /*override_associativity_test*/)
                    .split(r, ro, ri, 32)
                    .split(ri, rio, rii, 4)
                    .gpu_blocks(ro, DeviceAPI::Vulkan)
                    .gpu_threads(rio, DeviceAPI::Vulkan)
                    .vectorize(rii);
            } else {
                hist.update()
                    .atomic(true /*override_associativity_test*/)
                    .split(r, ro, ri, 32)
                    .gpu_blocks(ro, DeviceAPI::Vulkan)
                    .gpu_threads(ri, DeviceAPI::Vulkan);
            }
            auto kernels = compile_spirv_kernels(hist, args, "atomics_cas_loop_" + name, compile_target);
            ok &= check_vulkan_cas(name, kernels, min_cas_count);
        }
    }

    if (!ran_any) {
        printf("[SKIP] No CAS loop checks for target %s\n", jit_target.to_string().c_str());
        return 0;
    }

    if (!ok) {
        return 1;
    }
    printf("Success!\n");
    return 0;
}
