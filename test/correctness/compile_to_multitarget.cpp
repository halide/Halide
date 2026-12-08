#include "Halide.h"
#include "halide_test_dirs.h"

#include <cstdio>
#include <string_view>

using namespace Halide;

// Given a path like /path/to/some/file.ext, return file.ext
// If the path contains no separators (/ or \), just return it as-is
std::string leaf_name(const std::string &path) {
    size_t sep = std::min(path.rfind('/'), path.rfind('\\'));
    return path.substr(sep == std::string::npos ? 0 : sep + 1);
}

std::string get_output_path_prefix(const std::string &base) {
    return Internal::get_test_tmp_dir() + "halide_test_correctness_compile_to_multitarget_" + base;
}

// Verify that the header declares an entrypoint for the wrapper (fn_name) as
// well as for each subtarget (fn_name + suffix, suitably legalized into a
// valid identifier), so that callers can bypass the runtime-dispatching
// wrapper and call a specific subtarget directly.
void check_header_declares_all_entrypoints(const std::string &header_path,
                                           const std::string &fn_name,
                                           const std::vector<std::string> &suffixes) {
    auto header_data = Internal::read_entire_file(header_path);
    std::string_view header{header_data.data(), header_data.size()};

    std::vector<std::string> expected_names = {fn_name};
    for (const auto &suffix : suffixes) {
        expected_names.push_back(fn_name + "_" + Internal::c_print_name(suffix, false));
    }
    for (const auto &name : expected_names) {
        std::string decl = "int " + name + "(";
        internal_assert(header.find(decl) != std::string::npos)
            << "Did not find expected declaration '" << decl << "' in " << header_path;
    }
}

void test_compile_to_static_library(Func j) {
    std::string filename_prefix = get_output_path_prefix("c1");
    const char *a = get_host_target().os == Target::Windows ? ".lib" : ".a";

    std::vector<Target> targets = {
        Target("host-profile-no_bounds_query"),
        Target("host-profile"),
    };

    std::vector<std::string> files;
    files.push_back(filename_prefix + ".h");
    files.push_back(filename_prefix + a);

    for (auto f : files) {
        Internal::ensure_no_file_exists(f);
    }

    j.compile_to_multitarget_static_library(filename_prefix, j.infer_arguments(), targets);

    for (auto f : files) {
        Internal::assert_file_exists(f);
    }

    // TODO: would be nice to examine the contents of the library and verify the
    // sub-objects have the filenames we expect.
}

void test_compile_to_object_files(Func j) {
    std::string filename_prefix = get_output_path_prefix("c2");
    const char *o = get_host_target().os == Target::Windows ? ".obj" : ".o";

    std::vector<std::string> target_strings = {
        "host-profile-no_bounds_query",
        "host-profile",
    };

    std::vector<Target> targets;
    for (auto s : target_strings) {
        targets.emplace_back(s);
    }

    std::vector<std::string> files;
    files.push_back(filename_prefix + ".h");
    files.push_back(filename_prefix + "_runtime" + o);
    files.push_back(filename_prefix + "_wrapper" + o);
    for (auto s : target_strings) {
        files.push_back(filename_prefix + "-" + s + o);
    }

    for (auto f : files) {
        Internal::ensure_no_file_exists(f);
    }

    j.compile_to_multitarget_object_files(filename_prefix, j.infer_arguments(), targets, target_strings);

    for (auto f : files) {
        Internal::assert_file_exists(f);
    }

    check_header_declares_all_entrypoints(filename_prefix + ".h", j.name(), target_strings);
}

void test_compile_to_object_files_no_runtime(Func j) {
    std::string filename_prefix = get_output_path_prefix("c3");
    const char *o = get_host_target().os == Target::Windows ? ".obj" : ".o";

    std::vector<std::string> target_strings = {
        "host-profile-no_bounds_query-no_runtime",
        "host-profile-no_runtime",
    };

    std::vector<Target> targets;
    for (auto s : target_strings) {
        targets.emplace_back(s);
    }

    std::vector<std::string> files;
    files.push_back(filename_prefix + ".h");
    files.push_back(filename_prefix + "_wrapper" + o);
    for (auto s : target_strings) {
        files.push_back(filename_prefix + "-" + s + o);
    }

    for (auto f : files) {
        Internal::ensure_no_file_exists(f);
    }

    j.compile_to_multitarget_object_files(filename_prefix, j.infer_arguments(), targets, target_strings);

    for (auto f : files) {
        Internal::assert_file_exists(f);
    }
}

void test_compile_to_object_files_single_target(Func j) {
    std::string filename_prefix = get_output_path_prefix("c4");
    const char *o = get_host_target().os == Target::Windows ? ".obj" : ".o";

    std::vector<std::string> target_strings = {
        "host-debug",
    };

    std::vector<Target> targets;
    for (auto s : target_strings) {
        targets.emplace_back(s);
    }

    std::vector<std::string> files;
    files.push_back(filename_prefix + ".h");
    files.push_back(filename_prefix + o);

    for (auto f : files) {
        Internal::ensure_no_file_exists(f);
    }

    j.compile_to_multitarget_object_files(filename_prefix, j.infer_arguments(), targets, target_strings);

    for (auto f : files) {
        Internal::assert_file_exists(f);
    }
}

void test_compile_to_everything(Func j, bool do_object) {
    std::string filename_prefix = get_output_path_prefix(do_object ? "c5" : "c6");
    const char *a = get_host_target().os == Target::Windows ? ".lib" : ".a";
    const char *o = get_host_target().os == Target::Windows ? ".obj" : ".o";

    std::vector<std::string> target_strings = {
        "host-profile-no_bounds_query",
        "host-profile",
    };

    std::vector<Target> targets;
    for (auto s : target_strings) {
        targets.emplace_back(s);
    }

    std::vector<std::string> files;

    // single-file outputs
    for (const char *ext : {".h", ".halide_generated.cpp", ".py.cpp", ".pytorch.h", ".registration.cpp", ".schedule.h", a}) {
        if (do_object && !strcmp(ext, a)) continue;
        files.push_back(filename_prefix + ext);
    }
    if (do_object) {
        files.push_back(filename_prefix + "_runtime" + o);
        files.push_back(filename_prefix + "_wrapper" + o);
    }

    // multi-file outputs
    for (const auto &s : target_strings) {
        for (const char *ext : {".s", ".bc", ".featurization", ".ll", ".stmt", ".stmt.html", o}) {
            if (!do_object && !strcmp(ext, o)) continue;
            files.push_back(filename_prefix + "-" + s + ext);
        }
    }

    for (auto f : files) {
        Internal::ensure_no_file_exists(f);
    }

    // There isn't a public API that allows this directly, but Generators allow this
    // via command-line usage, so we'll test the internal API here.
    auto args = j.infer_arguments();
    auto module_producer = [&j, &args](const std::string &name, const Target &target) -> Module {
        return j.compile_to_module(args, name, target);
    };
    std::map<OutputFileType, std::string> outputs = {
        {OutputFileType::assembly, filename_prefix + ".s"},                     // IsMulti
        {OutputFileType::bitcode, filename_prefix + ".bc"},                     // IsMulti
        {OutputFileType::c_header, filename_prefix + ".h"},                     // IsSingle
        {OutputFileType::c_source, filename_prefix + ".halide_generated.cpp"},  // IsSingle
        // Note: compile_multitarget() doesn't produce cpp_stub output,
        // even if you pass this in.
        // {OutputFileType::cpp_stub, filename_prefix + ".stub.h"},  // IsSingle
        {OutputFileType::featurization, filename_prefix + ".featurization"},           // IsMulti
        {OutputFileType::function_info_header, filename_prefix + ".function_info.h"},  // IsSingle
        // Note: compile_multitarget() doesn't produce hlpipe output,
        // even if you pass this in (since the pipeline has already been lowered)
        // {OutputFileType::hlpipe, filename_prefix + ".hlpipe"},  // IsSingle
        {OutputFileType::llvm_assembly, filename_prefix + ".ll"},               // IsMulti
        {OutputFileType::object, filename_prefix + o},                          // IsMulti
        {OutputFileType::python_extension, filename_prefix + ".py.cpp"},        // IsSingle
        {OutputFileType::pytorch_wrapper, filename_prefix + ".pytorch.h"},      // IsSingle
        {OutputFileType::registration, filename_prefix + ".registration.cpp"},  // IsSingle
        {OutputFileType::schedule, filename_prefix + ".schedule.h"},            // IsSingle
        {OutputFileType::static_library, filename_prefix + a},                  // IsSingle
        {OutputFileType::stmt, filename_prefix + ".stmt"},                      // IsMulti
        {OutputFileType::stmt_html, filename_prefix + ".stmt.html"},            // IsMulti
    };
    if (do_object) {
        outputs.erase(OutputFileType::static_library);
    } else {
        outputs.erase(OutputFileType::object);
    }
    // The first argument to compile_multitarget is *function* name, not filename
    std::string function_name = leaf_name(filename_prefix);
    compile_multitarget(function_name, outputs, targets, target_strings, module_producer);

    for (auto f : files) {
        Internal::assert_file_exists(f);
    }

    check_header_declares_all_entrypoints(filename_prefix + ".h", function_name, target_strings);
}

void test_compile_to_word1_vector_targets(Func &j) {
    struct TestCase {
        const char *tag;
        std::vector<std::string> target_strings;
    };

    const TestCase cases[] = {
        {"c7",
         {"arm-64-linux-sve2-vector_bits_128-profile-no_bounds_query",
          "arm-64-linux-sve2-vector_bits_128-profile"}},
        {"c8",
         {"arm-64-linux-sve2-vector_bits_256",
          "arm-64-linux-sve2-vector_bits_128"}},
        {"c9",
         {"arm-64-linux-sme2-sme_svl512-profile-no_bounds_query",
          "arm-64-linux-sme2-sme_svl512-profile"}},
        {"c10",
         {"arm-64-linux-sme2-sme_svl512",
          "arm-64-linux-sme2-sme_svl128"}},
        {"c11",
         {"arm-64-macos-sme2-sme_svl512",
          "arm-64-macos"}},
    };

    for (const auto &tc : cases) {
        std::vector<Target> targets;
        bool all_supported = true;
        for (const auto &s : tc.target_strings) {
            targets.emplace_back(s);
            if (!targets.back().supported()) {
                all_supported = false;
            }
        }
        if (!all_supported) {
            continue;
        }

        const std::string filename_prefix = get_output_path_prefix(tc.tag);
        const std::string ext =
            Internal::get_output_info(targets.back()).at(OutputFileType::static_library).extension;
        const std::vector<std::string> files = {
            filename_prefix + ".h",
            filename_prefix + ext,
        };
        for (const auto &f : files) {
            Internal::ensure_no_file_exists(f);
        }

        j.compile_to_multitarget_static_library(filename_prefix, j.infer_arguments(), targets);

        for (const auto &f : files) {
            Internal::assert_file_exists(f);
        }
    }
}

int main(int argc, char **argv) {
    Param<float> factor("factor");
    Func f, g, h, j;
    Var x, y;
    f(x, y) = x + y;
    g(x, y) = cast<float>(f(x, y) + f(x + 1, y));
    h(x, y) = f(x, y) + g(x, y);
    j(x, y) = h(x, y) * 2 * factor;

    f.compute_root();
    g.compute_root();
    h.compute_root();

    test_compile_to_static_library(j);
    test_compile_to_object_files(j);
    test_compile_to_object_files_no_runtime(j);
    test_compile_to_object_files_single_target(j);
    test_compile_to_everything(j, /*do_object*/ true);
    test_compile_to_everything(j, /*do_object*/ false);
    test_compile_to_word1_vector_targets(j);

    printf("Success!\n");
    return 0;
}
