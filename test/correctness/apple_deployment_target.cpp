#include "Halide.h"
#include "halide_test_dirs.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace Halide;

namespace {

constexpr uint32_t kPlatformMacOS = 1;
constexpr uint32_t kPlatformIOS = 2;
constexpr uint32_t kPlatformIOSSimulator = 7;

void set_env_var(const char *name, const std::string &value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    if (value.empty()) {
        unsetenv(name);
    } else {
        setenv(name, value.c_str(), /*overwrite=*/1);
    }
#endif
}

struct ScopedEnv {
    const char *name;
    std::string old_value;
    bool had_old;

    ScopedEnv(const char *n, const std::string &value)
        : name(n) {
        const char *cur = getenv(name);
        had_old = (cur != nullptr);
        if (had_old) {
            old_value = cur;
        }
        set_env_var(name, value);
    }

    ~ScopedEnv() {
        set_env_var(name, had_old ? old_value : "");
    }
};

struct RecordingErrorReporter : public CompileTimeErrorReporter {
    std::vector<std::string> warnings;

    void warning(const char *msg) override {
        warnings.emplace_back(msg);
    }

    [[noreturn]] void error(const char *msg) override {
#ifdef HALIDE_WITH_EXCEPTIONS
        throw CompileError(msg);
#else
        fprintf(stderr, "%s\n", msg);
        abort();
#endif
    }
};

struct ScopedErrorReporter {
    RecordingErrorReporter reporter;

    ScopedErrorReporter() {
        set_custom_compile_time_error_reporter(&reporter);
    }

    ~ScopedErrorReporter() {
        set_custom_compile_time_error_reporter(nullptr);
    }
};

uint32_t read_u32_le(const char *bytes, size_t offset) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 0])) << 0) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 1])) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 2])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 3])) << 24);
}

bool check_macho_build_version(const char *obj_bytes, size_t obj_size,
                               const std::string &label,
                               uint32_t expected_platform,
                               Target::OSVersion expected_version) {
    constexpr uint32_t kMachOMagic64 = 0xfeedfacfu;
    constexpr uint32_t kLcBuildVersion = 0x32u;
    constexpr size_t kHeaderSize = 32;

    if (obj_size < kHeaderSize || read_u32_le(obj_bytes, 0) != kMachOMagic64) {
        fprintf(stderr, "[%s] Expected 64-bit Mach-O object (%zu bytes)\n", label.c_str(), obj_size);
        return false;
    }

    const uint32_t ncmds = read_u32_le(obj_bytes, 16);
    const uint32_t sizeofcmds = read_u32_le(obj_bytes, 20);
    if (kHeaderSize + sizeofcmds > obj_size) {
        fprintf(stderr, "[%s] Mach-O load commands extend past EOF\n", label.c_str());
        return false;
    }

    const uint32_t expected_packed =
        (static_cast<uint32_t>(expected_version.major_version) << 16) |
        (static_cast<uint32_t>(expected_version.minor_version) << 8) |
        static_cast<uint32_t>(expected_version.patch_version);

    size_t offset = kHeaderSize;
    for (uint32_t i = 0; i < ncmds; ++i) {
        if (offset + 8 > kHeaderSize + sizeofcmds) {
            break;
        }
        const uint32_t cmd = read_u32_le(obj_bytes, offset);
        const uint32_t cmdsize = read_u32_le(obj_bytes, offset + 4);
        if (cmdsize < 8 || offset + cmdsize > kHeaderSize + sizeofcmds) {
            break;
        }
        if (cmd == kLcBuildVersion && cmdsize >= 24) {
            const uint32_t platform = read_u32_le(obj_bytes, offset + 8);
            const uint32_t minos = read_u32_le(obj_bytes, offset + 12);
            if (platform != expected_platform || minos != expected_packed) {
                fprintf(stderr,
                        "[%s] LC_BUILD_VERSION mismatch: platform=%u minos=%u.%u.%u "
                        "(expected platform=%u minos=%d.%d.%d)\n",
                        label.c_str(), platform,
                        (minos >> 16) & 0xffffu, (minos >> 8) & 0xffu, minos & 0xffu,
                        expected_platform,
                        expected_version.major_version,
                        expected_version.minor_version,
                        expected_version.patch_version);
                return false;
            }
            return true;
        }
        offset += cmdsize;
    }

    fprintf(stderr, "[%s] Missing LC_BUILD_VERSION load command\n", label.c_str());
    return false;
}

bool check_archive_build_versions(const std::vector<char> &ar_bytes,
                                  const std::string &label,
                                  uint32_t expected_platform,
                                  Target::OSVersion expected_version,
                                  size_t expected_obj_members) {
    if (ar_bytes.size() < 8 || std::memcmp(ar_bytes.data(), "!<arch>\n", 8) != 0) {
        fprintf(stderr, "[%s] Missing BSD archive magic\n", label.c_str());
        return false;
    }

    size_t offset = 8;
    size_t obj_members = 0;
    while (offset + 60 <= ar_bytes.size()) {
        const char *hdr = ar_bytes.data() + offset;
        if (hdr[58] != '`' || hdr[59] != '\n') {
            fprintf(stderr, "[%s] Invalid archive member header\n", label.c_str());
            return false;
        }
        const size_t payload_size = static_cast<size_t>(std::strtoull(std::string(hdr + 48, 10).c_str(), nullptr, 10));
        offset += 60;
        if (payload_size > ar_bytes.size() - offset) {
            fprintf(stderr, "[%s] Truncated archive member payload\n", label.c_str());
            return false;
        }

        std::string name(hdr, 16);
        size_t data_offset = offset;
        size_t data_size = payload_size;
        if (name.compare(0, 3, "#1/") == 0) {
            const size_t ext_len = static_cast<size_t>(std::strtoull(name.c_str() + 3, nullptr, 10));
            if (ext_len > payload_size) {
                fprintf(stderr, "[%s] Invalid BSD extended name length\n", label.c_str());
                return false;
            }
            name.assign(ar_bytes.data() + offset, ext_len);
            data_offset += ext_len;
            data_size -= ext_len;
        }

        if (name.compare(0, 9, "__.SYMDEF") != 0 && name.compare(0, 1, "/") != 0) {
            const size_t nul = name.find('\0');
            const std::string clean_name = (nul == std::string::npos) ? name : name.substr(0, nul);
            if (!check_macho_build_version(ar_bytes.data() + data_offset, data_size,
                                           label + ":" + clean_name,
                                           expected_platform, expected_version)) {
                return false;
            }
            ++obj_members;
        }
        offset += payload_size + (payload_size & 1u);
    }

    if (obj_members != expected_obj_members) {
        fprintf(stderr, "[%s] Expected %zu object members, saw %zu\n",
                label.c_str(), expected_obj_members, obj_members);
        return false;
    }
    return true;
}

bool check_target_case(Func &f, const ImageParam &in,
                       const std::string &tag,
                       const std::string &target_str,
                       const std::string &expected_triple,
                       uint32_t expected_platform,
                       Target::OSVersion expected_version,
                       bool expect_clamping_warning,
                       const char *expected_cpu = nullptr) {
    Target target(target_str);
    if (!target.supported()) {
        printf("[SKIP] Target %s is not supported in this build of Halide.\n", target_str.c_str());
        return true;
    }

    const std::string tmp = Internal::get_test_tmp_dir();
    const std::string ll_path = tmp + "apple_deploy_" + tag + ".ll";
    const std::string obj_path = tmp + "apple_deploy_" + tag + ".o";
    Internal::ensure_no_file_exists(ll_path);
    Internal::ensure_no_file_exists(obj_path);

    ScopedErrorReporter err_scope;
    f.compile_to({{OutputFileType::llvm_assembly, ll_path},
                  {OutputFileType::object, obj_path}},
                 {in}, "f_apple_deploy", target.with_feature(Target::NoRuntime));

    const std::vector<char> ll_bytes = Internal::read_entire_file(ll_path);
    const std::string ll_text(ll_bytes.begin(), ll_bytes.end());
    const std::string needle = "target triple = \"" + expected_triple + "\"";
    if (ll_text.find(needle) == std::string::npos) {
        fprintf(stderr, "[%s] Expected LLVM IR to contain '%s'\n", tag.c_str(), needle.c_str());
        return false;
    }
    if (expected_cpu != nullptr) {
        const std::string cpu_needle = std::string("\"target-cpu\"=\"") + expected_cpu + "\"";
        if (ll_text.find(cpu_needle) == std::string::npos) {
            fprintf(stderr, "[%s] Expected LLVM IR to contain '%s'\n", tag.c_str(), cpu_needle.c_str());
            return false;
        }
    }

    const std::vector<char> obj_bytes = Internal::read_entire_file(obj_path);
    if (!check_macho_build_version(obj_bytes.data(), obj_bytes.size(), tag,
                                   expected_platform, expected_version)) {
        return false;
    }

    bool saw_clamping_warning = false;
    for (const std::string &w : err_scope.reporter.warnings) {
        if (w.find("clamping to") != std::string::npos) {
            saw_clamping_warning = true;
        }
    }
    if (expect_clamping_warning != saw_clamping_warning) {
        fprintf(stderr, "[%s] Clamping warning mismatch: expected=%d saw=%d (count=%zu)\n",
                tag.c_str(), (int)expect_clamping_warning, (int)saw_clamping_warning,
                err_scope.reporter.warnings.size());
        return false;
    }

    return true;
}

}  // namespace

int main(int argc, char **argv) {
    // Isolate from ambient host deployment target environment variables.
    ScopedEnv clear_ios("IPHONEOS_DEPLOYMENT_TARGET", "");
    ScopedEnv clear_macos("MACOSX_DEPLOYMENT_TARGET", "");

    ImageParam in(Int(32), 1, "in");
    Var x("x");
    Func f("f_apple_deploy");
    f(x) = in(x) + 1;

    // 1. Defaults, explicit OS version suffixes, and architecture floor clamping.
    if (!check_target_case(f, in, "default_ios", "arm-64-ios",
                           "aarch64-apple-ios15.0.0", kPlatformIOS, {15, 0, 0}, false, "apple-a7") ||
        !check_target_case(f, in, "ios17_cpu", "arm-64-ios17.0",
                           "aarch64-apple-ios17.0.0", kPlatformIOS, {17, 0, 0}, false, "apple-a7") ||
        !check_target_case(f, in, "ios18_cpu", "arm-64-ios18.0",
                           "aarch64-apple-ios18.0.0", kPlatformIOS, {18, 0, 0}, false, "apple-a10") ||
        !check_target_case(f, in, "ios26_cpu", "arm-64-ios26.0",
                           "aarch64-apple-ios26.0.0", kPlatformIOS, {26, 0, 0}, false, "apple-a12") ||
        !check_target_case(f, in, "ios18_arm64e_cpu", "arm-64-ios18.0-arm64e",
                           "arm64e-apple-ios18.0.0", kPlatformIOS, {18, 0, 0}, false, "apple-a12") ||
        !check_target_case(f, in, "ios26_arm64e_cpu", "arm-64-ios26.0-arm64e",
                           "arm64e-apple-ios26.0.0", kPlatformIOS, {26, 0, 0}, false, "apple-a12") ||
        !check_target_case(f, in, "default_macos", "arm-64-macos",
                           "arm64-apple-macosx11.0.0", kPlatformMacOS, {11, 0, 0}, false, "apple-m1") ||
        !check_target_case(f, in, "explicit_ios_patch", "arm-64-ios13.2.1",
                           "aarch64-apple-ios13.2.1", kPlatformIOS, {13, 2, 1}, false) ||
        !check_target_case(f, in, "explicit_ios_sim", "arm-64-ios14.0-simulator",
                           "aarch64-apple-ios14.0.0-simulator", kPlatformIOSSimulator, {14, 0, 0}, false, "apple-m1") ||
        !check_target_case(f, in, "ios18_sim_cpu", "arm-64-ios18.0-simulator",
                           "aarch64-apple-ios18.0.0-simulator", kPlatformIOSSimulator, {18, 0, 0}, false, "apple-m1") ||
        !check_target_case(f, in, "explicit_macos_arm64", "arm-64-macos13.5",
                           "arm64-apple-macosx13.5.0", kPlatformMacOS, {13, 5, 0}, false) ||
        !check_target_case(f, in, "explicit_macos_x86", "x86-64-macos10.15",
                           "x86_64-apple-macosx10.15.0", kPlatformMacOS, {10, 15, 0}, false) ||
        !check_target_case(f, in, "clamp_ios_sim", "arm-64-ios13.0-simulator",
                           "aarch64-apple-ios14.0.0-simulator", kPlatformIOSSimulator, {14, 0, 0}, true)) {
        return 1;
    }

    // 2. Environment variable fallback, cross-OS isolation, and Target precedence.
    {
        ScopedEnv ios_env("IPHONEOS_DEPLOYMENT_TARGET", "14.2");
        if (!check_target_case(f, in, "env_ios_fallback", "arm-64-ios",
                               "aarch64-apple-ios14.2.0", kPlatformIOS, {14, 2, 0}, false) ||
            !check_target_case(f, in, "env_ios_isolation", "arm-64-macos",
                               "arm64-apple-macosx11.0.0", kPlatformMacOS, {11, 0, 0}, false) ||
            !check_target_case(f, in, "env_ios_override", "arm-64-ios16.0",
                               "aarch64-apple-ios16.0.0", kPlatformIOS, {16, 0, 0}, false)) {
            return 1;
        }
    }
    {
        ScopedEnv ios_env("IPHONEOS_DEPLOYMENT_TARGET", "18.0");
        if (!check_target_case(f, in, "env_ios18_cpu", "arm-64-ios",
                               "aarch64-apple-ios18.0.0", kPlatformIOS, {18, 0, 0}, false, "apple-a10")) {
            return 1;
        }
    }
    {
        ScopedEnv macos_env("MACOSX_DEPLOYMENT_TARGET", "13.4");
        if (!check_target_case(f, in, "env_macos_fallback", "arm-64-macos",
                               "arm64-apple-macosx13.4.0", kPlatformMacOS, {13, 4, 0}, false)) {
            return 1;
        }
    }

    // 3. Static libraries, standalone runtime, compile_multitarget, and bad env vars.
    const std::string tmp = Internal::get_test_tmp_dir();
    if (Target("arm-64-macos").supported()) {
        // Clamped static library emits a single clamping warning (not repeated during archiving).
        const std::string clamped_a = tmp + "apple_deploy_clamped.a";
        Internal::ensure_no_file_exists(clamped_a);
        ScopedErrorReporter err_scope;
        f.compile_to({{OutputFileType::static_library, clamped_a}},
                     {in}, "f_clamped_a", Target("arm-64-macos10.15-no_runtime"));
        if (err_scope.reporter.warnings.size() != 1) {
            fprintf(stderr, "Expected 1 clamping warning for static library, saw %zu\n",
                    err_scope.reporter.warnings.size());
            return 1;
        }
        if (!check_archive_build_versions(Internal::read_entire_file(clamped_a),
                                          "clamped_static_lib", kPlatformMacOS, {11, 0, 0}, 1)) {
            return 1;
        }
    }

    if (Target("arm-64-ios").supported()) {
        // Explicit OS version static library ignores a malformed env var during codegen and archiving.
        {
            ScopedEnv bad_ios_env("IPHONEOS_DEPLOYMENT_TARGET", "notaversion");
            const std::string override_a = tmp + "apple_deploy_override.a";
            Internal::ensure_no_file_exists(override_a);
            f.compile_to({{OutputFileType::static_library, override_a}},
                         {in}, "f_override_a", Target("arm-64-ios14.0-no_runtime"));
            if (!check_archive_build_versions(Internal::read_entire_file(override_a),
                                              "override_env_static_lib", kPlatformIOS, {14, 0, 0}, 1)) {
                return 1;
            }
        }

        const Target ios14("arm-64-ios14.0");
        const std::string rt_obj = tmp + "apple_deploy_rt_ios14.o";
        Internal::ensure_no_file_exists(rt_obj);
        compile_standalone_runtime(rt_obj, ios14);
        const std::vector<char> rt_bytes = Internal::read_entire_file(rt_obj);
        if (!check_macho_build_version(rt_bytes.data(), rt_bytes.size(),
                                       "standalone_runtime_ios14", kPlatformIOS, {14, 0, 0})) {
            return 1;
        }

        const std::string mt_lib = tmp + "apple_deploy_mt_ios14.a";
        Internal::ensure_no_file_exists(mt_lib);
        compile_multitarget(
            "f_mt_ios14",
            {{OutputFileType::static_library, mt_lib}},
            {Target("arm-64-ios14.0-armv84a"), ios14},
            {},
            [&](const std::string &name, const Target &t) {
                return f.compile_to_module({in}, name, t);
            });
        if (!check_archive_build_versions(Internal::read_entire_file(mt_lib),
                                          "multitarget_ios14", kPlatformIOS, {14, 0, 0}, 4)) {
            return 1;
        }

#ifdef HALIDE_WITH_EXCEPTIONS
        auto expect_error = [](const char *label, auto &&fn) -> bool {
            try {
                fn();
            } catch (const Halide::Error &) {
                return true;
            }
            fprintf(stderr, "Expected Halide::Error for %s\n", label);
            return false;
        };

        if (!expect_error("mismatched compile_multitarget", [&]() {
                const std::string bad_mt = tmp + "apple_deploy_bad_mt.a";
                Internal::ensure_no_file_exists(bad_mt);
                compile_multitarget(
                    "f_mt_bad",
                    {{OutputFileType::static_library, bad_mt}},
                    {Target("arm-64-ios16.0-armv84a"), ios14},
                    {},
                    [&](const std::string &name, const Target &t) {
                        return f.compile_to_module({in}, name, t);
                    });
            })) {
            return 1;
        }

        for (const auto &bad : std::vector<std::pair<const char *, const char *>>{
                 {"IPHONEOS_DEPLOYMENT_TARGET", "notaversion"},
                 {"MACOSX_DEPLOYMENT_TARGET", "15..0"}}) {
            ScopedEnv bad_env(bad.first, bad.second);
            const Target t(std::string(bad.first) == "IPHONEOS_DEPLOYMENT_TARGET" ? "arm-64-ios-no_runtime" : "arm-64-macos-no_runtime");
            if (!expect_error(bad.first, [&]() {
                    f.compile_to_llvm_assembly(tmp + "apple_deploy_bad_env.ll", {in}, "f_bad_env", t);
                })) {
                return 1;
            }
        }
#endif
    }

    printf("Success!\n");
    return 0;
}
