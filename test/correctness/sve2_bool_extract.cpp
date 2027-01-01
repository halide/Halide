#include "Halide.h"
#include "halide_test_dirs.h"

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

using namespace Halide;
using namespace Halide::Internal;

namespace {

void set_env_var(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

std::string read_file_to_string(const std::string &path) {
    std::ifstream in(path);
    if (!in) {
        std::cerr << "Failed to open assembly file: " << path << "\n";
        std::exit(1);
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Extract the body of a single AArch64 ELF function from compiled assembly.
std::string extract_function_asm(const std::string &asm_text, const std::string &func_name) {
    std::istringstream in(asm_text);
    std::string line;
    std::string result;
    const std::string label = func_name + ":";
    bool in_func = false;
    while (std::getline(in, line)) {
        if (!in_func) {
            if (line.rfind(label, 0) == 0) {
                in_func = true;
            }
            continue;
        }
        if (line.find(".Lfunc_end") != std::string::npos ||
            line.find(".size\t" + func_name + ",") != std::string::npos) {
            break;
        }
        result += line;
        result += '\n';
    }
    return result;
}

// Check whether the generated AArch64 function body masks the low bit (bit 0)
// when narrowing an extracted integer lane to uint1/bool.
// On broken LLVM versions (https://github.com/llvm/llvm-project/issues/257039),
// the function spills the SVE vector to the stack and executes `ldrb wN, [...]`
// followed directly by `strh`/`strb` with no bit-0 mask at all.
bool asm_masks_bit0(const std::string &func_asm) {
    static const std::regex mask_re(
        R"(\b(and|ands)\s+[wxz]\d+(?:\.[bhsd])?,\s*[wxz]\d+(?:\.[bhsd])?,\s*#(0x)?1\b|\bubfx\s+[wx]\d+,\s*[wx]\d+,\s*#0,\s*#1\b|\btst\s+[wx]\d+,\s*#(0x)?1\b)");
    return std::regex_search(func_asm, mask_re);
}

std::string compile_and_extract_sve2_asm(Func &f,
                                         const std::vector<Argument> &args,
                                         const std::string &name,
                                         const Target &sve2_target) {
    const std::string asm_path = Internal::get_test_tmp_dir() + name + ".s";
    Internal::ensure_no_file_exists(asm_path);
    f.compile_to_assembly(asm_path, args, name, sve2_target);
    Internal::assert_file_exists(asm_path);
    std::string text = read_file_to_string(asm_path);
    return extract_function_asm(text, name);
}

int run_upstream_llvm_bug_sentinel(const Target &sve2_target) {
    // Ensure the Halide workaround is disabled even if invoked directly without
    // CTest's ENVIRONMENT property.
    if (Internal::get_env_variable("HL_DISABLE_LLVM_SVE_I1_WORKAROUND").empty()) {
        set_env_var("HL_DISABLE_LLVM_SVE_I1_WORKAROUND", "1");
    }

    Param<int16_t> a("a"), b("b");
    Var x("x");
    Func f("sve2_bool_extract_sentinel_i16");
    f(x) = cast<int16_t>(cast<bool>(saturating_add(a, b)));

    std::string func_asm = compile_and_extract_sve2_asm(
        f, {a, b}, "sve2_bool_extract_sentinel_i16", sve2_target);
    if (func_asm.empty()) {
        std::cerr << "Failed to locate function body in generated SVE2 assembly.\n";
        return 1;
    }

    if (!asm_masks_bit0(func_asm)) {
        std::cerr << "Expected failure: upstream LLVM bug "
                     "https://github.com/llvm/llvm-project/issues/257039 is still present "
                     "(no bit-0 mask emitted for uint1(saturating_add(int16, int16)) on SVE2):\n"
                  << func_asm << "\n";
        return 1;
    }

    // If running natively on an SVE2 host, also verify runtime execution with
    // the workaround disabled before declaring the LLVM bug fixed.
    Target jit_target = get_jit_target_from_environment();
    if (jit_target.has_feature(Target::SVE2)) {
        a.set(0);
        b.set(-7);
        Buffer<int16_t> out = f.realize({1}, jit_target);
        if (out(0) != 1) {
            std::cerr << "Expected failure: upstream LLVM bug #257039 still miscompiles "
                         "at runtime on SVE2 (got "
                      << out(0) << ", expected 1).\n";
            return 1;
        }
    }

    // Exiting 0 with "Success!" intentionally fails CTest's EXPECT_FAILURE
    // (WILL_FAIL) check to alert maintainers to remove the Halide workaround.
    std::cout << "Success! Upstream LLVM bug "
                 "https://github.com/llvm/llvm-project/issues/257039 appears to be fixed; "
                 "remove workaround_aarch64_sve_bitcast_i1_extract() and this sentinel test.\n";
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    Target sve2_target("arm-64-linux-arm_dot_prod-arm_fp16-sve2-vector_bits_128-no_asserts-no_bounds_query-no_runtime");
    if (!sve2_target.supported()) {
        printf("[SKIP] AArch64 SVE2 target is not supported by this LLVM build.\n");
        return 0;
    }

    if (argc > 1 && std::string(argv[1]) == "--check-upstream-llvm-bug") {
        return run_upstream_llvm_bug_sentinel(sve2_target);
    }

    Var x("x");

    // 1. AOT SVE2 assembly checks across i8, i16 (silent miscompile without
    // workaround) and i32 (SelectionDAG assertion crash without workaround),
    // plus i64 and vectorized SVE2 extraction.
    {
        Param<uint8_t> a("a"), b("b");
        Func f("sve2_bool_extract_u8");
        f(x) = cast<uint8_t>(cast<bool>(saturating_sub(a, b)));
        std::string func_asm = compile_and_extract_sve2_asm(f, {a, b}, "sve2_bool_extract_u8", sve2_target);
        if (!asm_masks_bit0(func_asm)) {
            std::cerr << "SVE2 u8 bool extract missing bit-0 mask:\n"
                      << func_asm << "\n";
            return 1;
        }
    }

    {
        Param<int16_t> a("a"), b("b");
        Func f("sve2_bool_extract_i16");
        f(x) = cast<int16_t>(cast<bool>(saturating_add(a, b)));
        std::string func_asm = compile_and_extract_sve2_asm(f, {a, b}, "sve2_bool_extract_i16", sve2_target);
        if (!asm_masks_bit0(func_asm)) {
            std::cerr << "SVE2 i16 bool extract missing bit-0 mask:\n"
                      << func_asm << "\n";
            return 1;
        }
    }

    {
        Param<int32_t> a("a"), b("b");
        Func f("sve2_bool_extract_i32");
        f(x) = cast<int32_t>(cast<bool>(saturating_add(a, b)));
        std::string func_asm = compile_and_extract_sve2_asm(f, {a, b}, "sve2_bool_extract_i32", sve2_target);
        if (!asm_masks_bit0(func_asm)) {
            std::cerr << "SVE2 i32 bool extract missing bit-0 mask:\n"
                      << func_asm << "\n";
            return 1;
        }
    }

    {
        Param<int64_t> a("a"), b("b");
        Func f("sve2_bool_extract_i64");
        f(x) = cast<int64_t>(cast<bool>(saturating_add(a, b)));
        std::string func_asm = compile_and_extract_sve2_asm(f, {a, b}, "sve2_bool_extract_i64", sve2_target);
        if (!asm_masks_bit0(func_asm)) {
            std::cerr << "SVE2 i64 bool extract missing bit-0 mask:\n"
                      << func_asm << "\n";
            return 1;
        }
    }

    // Vectorized SVE2 computation followed by lane extraction and bool cast
    // (exercises direct <vscale x N x iM> extractelement -> trunc to i1).
    {
        ImageParam in_i32(Int(32), 1, "in_i32");
        Func v("sve2_vec_i32");
        v(x) = saturating_add(in_i32(x), Expr(int32_t(-7)));
        v.compute_root().vectorize(x, 4);

        Func f("sve2_vec_extract_i32");
        f(x) = cast<int32_t>(cast<bool>(v(0) + x));
        // Compile for SVE2: must not trigger SelectionDAG ICE.
        compile_and_extract_sve2_asm(f, {in_i32}, "sve2_vec_extract_i32", sve2_target);
    }

    // 2. JIT runtime verification on the current target (including native SVE2
    // hosts such as ARM Linux CI).
    Target jit_target = get_jit_target_from_environment();
    {
        // Exact reproducers from fuzz_codegen on arm-64-linux-...-sve2-vector_bits_128.
        Func f1("jit_i16_const");
        f1(x) = cast<int16_t>(cast<bool>(saturating_add(cast<int16_t>(0), cast<int16_t>(-7))));
        Buffer<int16_t> b1 = f1.realize({1}, jit_target);
        if (b1(0) != 1) {
            std::cerr << "jit_i16_const mismatch: got " << b1(0) << ", expected 1\n";
            return 1;
        }

        Func f2("jit_u8_const");
        f2(x) = cast<uint8_t>(cast<bool>(saturating_sub(cast<uint8_t>(154), cast<uint8_t>(4))));
        Buffer<uint8_t> b2 = f2.realize({1}, jit_target);
        if (b2(0) != 0) {
            std::cerr << "jit_u8_const mismatch: got " << static_cast<int>(b2(0)) << ", expected 0\n";
            return 1;
        }

        Param<int16_t> pa("pa"), pb("pb");
        Func f3("jit_i16_param");
        f3(x) = cast<int16_t>(cast<bool>(saturating_add(pa, pb)));
        for (int16_t v : {int16_t(-7), int16_t(-8), int16_t(0), int16_t(1), int16_t(150), int16_t(255)}) {
            pa.set(0);
            pb.set(v);
            Buffer<int16_t> b3 = f3.realize({1}, jit_target);
            int16_t expected = static_cast<int16_t>(v & 1);
            if (b3(0) != expected) {
                std::cerr << "jit_i16_param mismatch for v=" << v
                          << ": got " << b3(0) << ", expected " << expected << "\n";
                return 1;
            }
        }

        Param<int32_t> p32a("p32a"), p32b("p32b");
        Func f4("jit_i32_param");
        f4(x) = cast<int32_t>(cast<bool>(saturating_add(p32a, p32b)));
        p32a.set(0);
        p32b.set(-7);
        Buffer<int32_t> b4 = f4.realize({1}, jit_target);
        if (b4(0) != 1) {
            std::cerr << "jit_i32_param mismatch: got " << b4(0) << ", expected 1\n";
            return 1;
        }
    }

    printf("Success!\n");
    return 0;
}
