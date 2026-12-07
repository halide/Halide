// Exercises the generator compile cache (HL_CACHE_DIR) that execute_generator
// uses to avoid recompiling unchanged pipelines. Only meaningful when Halide
// was built with serialization support (the cache keys pipelines by their
// serialized form); TEST_WITH_SERIALIZATION is defined by CMake in that case.
//
// The cache is verified behaviorally, using only the public API. Each
// generation runs in a *separate child process* (by re-exec'ing this test with
// --gen), matching how a real build invokes one generator process per library.
// This matters: Halide's global unique-name counter advances within a process,
// so two build_pipeline() calls in the same process serialize differently and
// would never share a cache key -- but two fresh processes start from the same
// counter and produce identical pipelines, keys, and artifacts. We tamper with
// a cached artifact and check whether a later run reproduces the tampered bytes
// (a hit) or freshly compiled bytes (a miss).

#include "Halide.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

using namespace Halide;

namespace {

// A trivial generator with a GeneratorParam that changes the pipeline, so we
// can verify that changing it produces a different cache key.
class CacheAdd : public Generator<CacheAdd> {
public:
    GeneratorParam<int> offset{"offset", 0};
    Input<Buffer<int32_t, 1>> input{"input"};
    Output<Buffer<int32_t, 1>> output{"output"};

    void generate() {
        Var x;
        output(x) = input(x) + offset;
    }
};

// Run one generation into `outdir` with the given offset. Used by the --gen
// child process. HL_CACHE_DIR is inherited from the parent's environment.
int generate_one(const std::string &outdir, const std::string &offset, bool coff = false,
                 const std::string &target_override = "") {
    Internal::ExecuteGeneratorArgs args;
    args.output_dir = outdir;
    args.output_types = {coff ? OutputFileType::static_library : OutputFileType::object,
                         OutputFileType::c_header};
    if (!target_override.empty()) {
        args.targets = {Target(target_override)};
    } else {
        args.targets = {coff ? Target("x86-64-windows-no_runtime") : get_host_target()};
    }
    args.generator_name = "cache_add";
    args.generator_params = {{"offset", offset}};
#ifdef HALIDE_WITH_EXCEPTIONS
    try {
#endif
        Internal::execute_generator(args);
#ifdef HALIDE_WITH_EXCEPTIONS
    } catch (const CompileError &e) {
        std::cerr << e.what();
        return 1;
    }
#endif
    return 0;
}

// Generate a standalone runtime named "rt" into `outdir` with the given export
// symbol prefix. Used by the --runtime child process.
int generate_runtime(const std::string &outdir, const std::string &prefix) {
    Internal::ExecuteGeneratorArgs args;
    args.output_dir = outdir;
    args.output_types = {OutputFileType::object};
    args.targets = {get_host_target()};
    args.runtime_name = "rt";
    args.generator_params = {{"runtime_prefixes.export", prefix}};
    Internal::execute_generator(args);
    return 0;
}

}  // namespace

HALIDE_REGISTER_GENERATOR(CacheAdd, cache_add)

#ifdef TEST_WITH_SERIALIZATION

namespace {

namespace fs = std::filesystem;

// Return 1 from main() on failure; the test harness treats that as a failure.
// (assert() is compiled out in release builds, so we can't rely on it.)
#define check(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::cerr << "FAILED: " #cond " (line " << __LINE__ << ")\n"; \
            return 1;                                                     \
        }                                                                 \
    } while (0)

std::vector<uint8_t> read_all(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

void set_env(const char *name, const std::string &value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), /*overwrite*/ 1);
#endif
}

void set_cache_dir(const std::string &dir) {
    set_env("HL_CACHE_DIR", dir);
}

// Find the single cached blob for a given output type (blobs are named "f<int>"
// where <int> is the OutputFileType value). Returns an empty path if not found.
fs::path find_blob(const fs::path &entries, OutputFileType type) {
    const std::string want = "f" + std::to_string((int)type);
    if (!fs::exists(entries)) {
        return {};
    }
    for (const auto &e : fs::recursive_directory_iterator(entries)) {
        if (e.is_regular_file() && e.path().filename() == want) {
            return e.path();
        }
    }
    return {};
}

}  // namespace

int main(int argc, char **argv) {
    // Child mode: perform exactly one generation and exit.
    if (argc == 4 && std::string(argv[1]) == "--gen") {
        return generate_one(argv[2], argv[3]);
    }
    if (argc == 5 && std::string(argv[1]) == "--gen" && std::string(argv[4]) == "--coff") {
        return generate_one(argv[2], argv[3], true);
    }
    if (argc == 4 && std::string(argv[1]) == "--runtime") {
        return generate_runtime(argv[2], argv[3]);
    }
    if (argc == 6 && std::string(argv[1]) == "--gen" && std::string(argv[4]) == "--target") {
        return generate_one(argv[2], argv[3], false, argv[5]);
    }

    const std::string self = fs::absolute(argv[0]).string();
    const fs::path tmp =
        fs::temp_directory_path() / ("hlgc_" + std::to_string(std::random_device{}()));
    fs::remove_all(tmp);
    const fs::path cache = tmp / "cache";
    const fs::path entries = cache / "entries";
    fs::create_directories(cache);

    // Children inherit HL_CACHE_DIR from our environment.
    set_cache_dir(cache.string());

    // The generator's object output uses the platform-appropriate extension
    // (.obj on Windows, .o elsewhere); see Module.cpp's get_output_info.
    const std::string obj_ext =
        Internal::get_output_info(get_host_target()).at(OutputFileType::object).extension;

    // Run one generation in a fresh child process; returns the object path.
    const auto run = [&](const std::string &sub, const std::string &offset) -> fs::path {
        const fs::path outdir = tmp / sub;
        fs::create_directories(outdir);
        (void)Internal::run_process({self, "--gen", outdir.string(), offset});
        return outdir / ("cache_add" + obj_ext);
    };

    // 1. First compile of offset=1: this populates the cache.
    const fs::path obj_a = run("a", "1");
    check(fs::exists(obj_a));
    const std::vector<uint8_t> real_obj = read_all(obj_a);

    // Tamper with the cached object blob so a genuine cache hit is observable:
    // a restored object will contain these sentinel bytes, a recompiled one
    // will not.
    const fs::path blob = find_blob(entries, OutputFileType::object);
    check(!blob.empty());
    const std::vector<uint8_t> sentinel = {'S', 'E', 'N', 'T', 'I', 'N', 'E', 'L'};
    {
        std::ofstream f(blob, std::ios::binary | std::ios::trunc);
        f.write((const char *)sentinel.data(), sentinel.size());
    }

    // 2. Same inputs, fresh output dir: a cache hit that restores the (tampered)
    //    bytes, proving the object came from the cache rather than a recompile.
    const fs::path obj_b = run("b", "1");
    check(read_all(obj_b) == sentinel);

    // HL_LLVM_ARGS can change codegen, so it is part of the key: setting it
    // misses instead of restoring the sentinel.
    set_env("HL_LLVM_ARGS", "-misched-regpressure=false");
    const fs::path obj_llvm_args = run("llvm-args", "1");
    set_env("HL_LLVM_ARGS", "");
    check(fs::exists(obj_llvm_args));
    check(read_all(obj_llvm_args) != sentinel);

    // 3. A different GeneratorParam changes the pipeline, so the key differs and
    //    the run recompiles rather than restoring the sentinel.
    const fs::path obj_c = run("c", "2");
    check(read_all(obj_c) != sentinel);
    check(read_all(obj_c) != real_obj);

    // A complete cache entry is not a hit if its output cannot be replaced.
    // A nonempty directory blocks both rename and copy on every platform,
    // including when the test runs with permission to write read-only files.
    const fs::path blocked_dir = tmp / "blocked";
    const fs::path blocked_obj = blocked_dir / ("cache_add" + obj_ext);
    fs::create_directories(blocked_obj);
    { std::ofstream marker(blocked_obj / "keep"); }
    const int blocked_status = Internal::run_process(
        {self, "--gen", blocked_dir.string(), "2"});
    check(blocked_status != 0);
    check(fs::exists(blocked_obj / "keep"));
    check(!fs::exists(blocked_obj.string() + ".hlcache.tmp"));
    check(!fs::exists((blocked_dir / "cache_add.h").string() + ".hlcache.tmp"));

    // Once the obstruction is removed, the cached implementation restores.
    fs::remove_all(blocked_obj);
    check(Internal::run_process({self, "--gen", blocked_dir.string(), "2"}) == 0);
    check(read_all(blocked_obj) == read_all(obj_c));

    // 4. Corrupt every cache entry (drop manifests): the next offset=1 run must
    //    treat the entry as a miss and recompile the real object.
    for (const auto &e : fs::recursive_directory_iterator(entries)) {
        if (e.path().filename() == "manifest.txt") {
            fs::remove(e.path());
        }
    }
    const fs::path obj_d = run("d", "1");
    check(read_all(obj_d) == real_obj);

    // 5. The standalone runtime's symbol prefixes are part of its key: a
    //    runtime with a different prefix misses instead of restoring the
    //    tampered blob.
    {
        const fs::path rt_cache = tmp / "rt-cache";
        fs::create_directories(rt_cache);
        set_cache_dir(rt_cache.string());
        const auto run_runtime = [&](const std::string &sub, const std::string &prefix) -> fs::path {
            const fs::path outdir = tmp / sub;
            fs::create_directories(outdir);
            (void)Internal::run_process({self, "--runtime", outdir.string(), prefix});
            return outdir / ("rt" + obj_ext);
        };

        check(fs::exists(run_runtime("rt-a", "rt_a_")));
        const fs::path rt_blob = find_blob(rt_cache / "entries", OutputFileType::object);
        check(!rt_blob.empty());
        {
            std::ofstream f(rt_blob, std::ios::binary | std::ios::trunc);
            f.write((const char *)sentinel.data(), sentinel.size());
        }
        check(read_all(run_runtime("rt-a-again", "rt_a_")) == sentinel);

        const fs::path rt_b = run_runtime("rt-b", "rt_b_");
        check(fs::exists(rt_b));
        check(read_all(rt_b) != sentinel);
    }

    if (Target("x86-64-windows-no_runtime").supported()) {
        // A failed fresh COFF archive write must not publish a cache entry.
        const fs::path coff_cache = tmp / "coff-cache";
        const fs::path coff_entries = coff_cache / "entries";
        const fs::path coff_dir = tmp / "coff";
        const fs::path archive = coff_dir / "cache_add.lib";
        fs::create_directories(coff_cache);
        fs::create_directories(archive);
        { std::ofstream marker(archive / "keep"); }
        set_cache_dir(coff_cache.string());
        const std::vector<std::string> command = {self, "--gen", coff_dir.string(), "1", "--coff"};
        check(Internal::run_process(command) != 0);
        check(fs::exists(archive / "keep"));
        if (fs::exists(coff_entries)) {
            for (const auto &entry : fs::recursive_directory_iterator(coff_entries)) {
                check(entry.path().filename() != "manifest.txt");
            }
        }

        fs::remove_all(archive);
        check(Internal::run_process(command) == 0);
        check(!read_all(archive).empty());

        // Tampering with the published archive makes a normal hit observable.
        const fs::path archive_blob = find_blob(coff_entries, OutputFileType::static_library);
        check(!archive_blob.empty());
        {
            std::ofstream f(archive_blob, std::ios::binary | std::ios::trunc);
            f.write((const char *)sentinel.data(), sentinel.size());
        }
        check(Internal::run_process(command) == 0);
        check(read_all(archive) == sentinel);
        check(Internal::run_process({self, "--gen", coff_dir.string(), "2", "--coff"}) == 0);
        check(!read_all(archive).empty() && read_all(archive) != sentinel);
    }

    if (Target("arm-64-ios-no_runtime").supported()) {
        // Deployment target env var is part of the cache key when no OS version
        // is set on the Target, and ignored when one is explicitly set.
        const auto run_ios = [&](const std::string &sub, const std::string &target_str, fs::path &out_obj) -> int {
            const fs::path outdir = tmp / sub;
            fs::create_directories(outdir);
            out_obj = outdir / "cache_add.o";
            return Internal::run_process({self, "--gen", outdir.string(), "1", "--target", target_str});
        };
        const auto populate_and_tamper = [&](const std::string &cache_name, const std::string &sub,
                                             const std::string &target_str) -> bool {
            const fs::path dir = tmp / cache_name;
            fs::create_directories(dir);
            set_cache_dir(dir.string());
            fs::path obj;
            if (run_ios(sub, target_str, obj) != 0 || !fs::exists(obj)) {
                return false;
            }
            const fs::path b = find_blob(dir / "entries", OutputFileType::object);
            if (b.empty()) {
                return false;
            }
            std::ofstream f(b, std::ios::binary | std::ios::trunc);
            f.write((const char *)sentinel.data(), sentinel.size());
            return true;
        };

        set_env("IPHONEOS_DEPLOYMENT_TARGET", "14.0");
        check(populate_and_tamper("ios-cache", "ios-a", "arm-64-ios-no_runtime"));
        fs::path ios_out;
        check(run_ios("ios-b", "arm-64-ios-no_runtime", ios_out) == 0);
        check(read_all(ios_out) == sentinel);  // Same env var -> hit.
        set_env("IPHONEOS_DEPLOYMENT_TARGET", "16.0");
        check(run_ios("ios-c", "arm-64-ios-no_runtime", ios_out) == 0);
        check(read_all(ios_out) != sentinel);  // Different env var -> miss.

        set_env("IPHONEOS_DEPLOYMENT_TARGET", "15.0");
        check(populate_and_tamper("ios-explicit-cache", "ios-exp-a", "arm-64-ios14.0-no_runtime"));
        set_env("IPHONEOS_DEPLOYMENT_TARGET", "17.0");
        check(run_ios("ios-exp-b", "arm-64-ios14.0-no_runtime", ios_out) == 0);
        check(read_all(ios_out) == sentinel);  // Explicit OS version ignores env var -> hit.
        set_env("IPHONEOS_DEPLOYMENT_TARGET", "");
    }

    fs::remove_all(tmp);
    std::cout << "Success!\n";
    return 0;
}

#else  // TEST_WITH_SERIALIZATION

int main() {
    std::cout << "[SKIP] generator_cache requires WITH_SERIALIZATION.\n";
    return 0;
}

#endif  // TEST_WITH_SERIALIZATION
