#include "Halide.h"
#include "halide_test_dirs.h"

#include <cstdio>
#include <regex>
#include <string>

using namespace Halide;

int main(int argc, char **argv) {
    const char *symbols[] = {
        "halide_default_get_symbol",
        "halide_default_load_library",
        "halide_default_get_library_symbol",
        "halide_get_symbol",
        "halide_load_library",
        "halide_get_library_symbol",
        "halide_set_custom_get_symbol",
        "halide_set_custom_load_library",
        "halide_set_custom_get_library_symbol",
    };

    int checked = 0;
    for (const char *base : {"arm-64-ios", "arm-64-ios-simulator", "x86-64-ios-simulator"}) {
        for (bool metal : {false, true}) {
            const std::string name = std::string(base) + (metal ? "-metal" : "");
            const Target target(name);
            if (!target.supported()) {
                printf("Target %s is not supported in this build of Halide.\n", name.c_str());
                continue;
            }

            const std::string path = Internal::get_test_tmp_dir() + "ios_runtime_symbols_" + name + ".ll";
            Internal::ensure_no_file_exists(path);
            // compile_standalone_runtime only emits objects and archives.
            // Compile the same empty module directly to inspect its LLVM IR.
            Module runtime("standalone_runtime", target);
            runtime.compile({{OutputFileType::llvm_assembly, path}});
            const auto bytes = Internal::read_entire_file(path);
            const std::string ir(bytes.begin(), bytes.end());
            for (const char *symbol : symbols) {
                // Require a public definition, not a declaration or an address
                // referenced by another function.
                const std::regex definition(std::string("(^|\n)define (weak|weak_odr) [^\n]*@") + symbol + "\\(");
                if (!std::regex_search(ir, definition)) {
                    fprintf(stderr, "%s: missing externally visible definition of %s\n", name.c_str(), symbol);
                    return 1;
                }
            }
            ++checked;
        }
    }

    if (checked == 0) {
        printf("[SKIP] No supported iOS targets in this build of Halide.\n");
    } else {
        printf("Success!\n");
    }
    return 0;
}
