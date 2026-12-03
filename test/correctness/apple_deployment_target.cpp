#include "Halide.h"
#include "halide_test_dirs.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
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
        if (had_old) {
            set_env_var(name, old_value);
        } else {
            set_env_var(name, "");
        }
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
    uint32_t val = 0;
    val |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 0])) << 0;
    val |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 1])) << 8;
    val |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 2])) << 16;
    val |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 3])) << 24;
    return val;
}

uint32_t encode_macho_version(int maj, int min, int pat) {
    return (static_cast<uint32_t>(maj) << 16) |
           (static_cast<uint32_t>(min) << 8) |
           static_cast<uint32_t>(pat);
}

bool check_macho_build_version_span(const char *obj_bytes, size_t obj_size,
                                    const std::string &label,
                                    uint32_t expected_platform,
                                    Target::OSVersion expected_version) {
    constexpr uint32_t kMachOMagic64 = 0xfeedfacfu;
    constexpr uint32_t kMachOMagic32 = 0xfeedfaceu;
    constexpr uint32_t kLcBuildVersion = 0x32u;
    constexpr uint32_t kLcVersionMinMacOSX = 0x24u;
    constexpr uint32_t kLcVersionMinIPhoneOS = 0x25u;

    if (obj_size < 28) {
        fprintf(stderr, "[%s] Object file too small (%zu bytes)\n", label.c_str(), obj_size);
        return false;
    }

    const uint32_t magic = read_u32_le(obj_bytes, 0);
    size_t header_size = 0;
    if (magic == kMachOMagic64) {
        header_size = 32;
    } else if (magic == kMachOMagic32) {
        header_size = 28;
    } else {
        fprintf(stderr, "[%s] Unexpected Mach-O magic 0x%08x\n", label.c_str(), magic);
        return false;
    }

    if (obj_size < header_size) {
        fprintf(stderr, "[%s] Truncated Mach-O header\n", label.c_str());
        return false;
    }

    const uint32_t ncmds = read_u32_le(obj_bytes, 16);
    const uint32_t sizeofcmds = read_u32_le(obj_bytes, 20);
    if (header_size + sizeofcmds > obj_size) {
        fprintf(stderr, "[%s] Mach-O load commands extend past EOF\n", label.c_str());
        return false;
    }

    const uint32_t expected_packed = encode_macho_version(
        expected_version.major_version,
        expected_version.minor_version,
        expected_version.patch_version);

    size_t offset = header_size;
    for (uint32_t i = 0; i < ncmds; ++i) {
        if (offset + 8 > header_size + sizeofcmds) {
            fprintf(stderr, "[%s] Truncated load command %u\n", label.c_str(), i);
            return false;
        }
        const uint32_t cmd = read_u32_le(obj_bytes, offset);
        const uint32_t cmdsize = read_u32_le(obj_bytes, offset + 4);
        if (cmdsize < 8 || offset + cmdsize > header_size + sizeofcmds) {
            fprintf(stderr, "[%s] Invalid load command size %u\n", label.c_str(), cmdsize);
            return false;
        }

        if (cmd == kLcBuildVersion) {
            if (cmdsize < 24) {
                fprintf(stderr, "[%s] Truncated LC_BUILD_VERSION\n", label.c_str());
                return false;
            }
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
        if (cmd == kLcVersionMinMacOSX || cmd == kLcVersionMinIPhoneOS) {
            if (cmdsize < 16) {
                fprintf(stderr, "[%s] Truncated LC_VERSION_MIN\n", label.c_str());
                return false;
            }
            const uint32_t version = read_u32_le(obj_bytes, offset + 8);
            const uint32_t platform = (cmd == kLcVersionMinMacOSX) ? kPlatformMacOS : kPlatformIOS;
            if (platform != expected_platform || version != expected_packed) {
                fprintf(stderr,
                        "[%s] LC_VERSION_MIN mismatch: platform=%u version=%u.%u.%u "
                        "(expected platform=%u version=%d.%d.%d)\n",
                        label.c_str(), platform,
                        (version >> 16) & 0xffffu, (version >> 8) & 0xffu, version & 0xffu,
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

    fprintf(stderr, "[%s] Missing LC_BUILD_VERSION / LC_VERSION_MIN load command\n", label.c_str());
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
    while (offset < ar_bytes.size()) {
        if (ar_bytes.size() - offset < 60) {
            fprintf(stderr, "[%s] Truncated archive member header\n", label.c_str());
            return false;
        }
        const char *hdr = ar_bytes.data() + offset;
        if (hdr[58] != '`' || hdr[59] != '\n') {
            fprintf(stderr, "[%s] Invalid archive member fmag\n", label.c_str());
            return false;
        }
        std::string size_str(hdr + 48, 10);
        const size_t payload_size = static_cast<size_t>(std::strtoull(size_str.c_str(), nullptr, 10));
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
            if (!check_macho_build_version_span(ar_bytes.data() + data_offset, data_size,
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

bool check_target_case(const std::string &tag,
                       const std::string &target_str,
                       const std::string &expected_triple,
                       uint32_t expected_platform,
                       Target::OSVersion expected_version,
                       bool expect_clamping_warning) {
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

    ImageParam in(Int(32), 1, "in");
    Var x("x");
    Func f("f_apple_deploy");
    f(x) = in(x) + 1;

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

    const std::vector<char> obj_bytes = Internal::read_entire_file(obj_path);
    if (!check_macho_build_version_span(obj_bytes.data(), obj_bytes.size(), tag,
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

    // 1. Built-in defaults when neither Target::min_os_version nor env var is set.
    if (!check_target_case("default_ios_arm64", "arm-64-ios",
                           "aarch64-apple-ios15.0.0", kPlatformIOS, {15, 0, 0}, false) ||
        !check_target_case("default_macos_arm64", "arm-64-macos",
                           "arm64-apple-macosx11.0.0", kPlatformMacOS, {11, 0, 0}, false) ||
        !check_target_case("default_macos_x86_64", "x86-64-macos",
                           "x86_64-apple-macosx11.0.0", kPlatformMacOS, {11, 0, 0}, false)) {
        return 1;
    }

    // 2. Explicit OS version suffixes on iOS and macOS targets.
    if (!check_target_case("explicit_ios_14", "arm-64-ios14.0",
                           "aarch64-apple-ios14.0.0", kPlatformIOS, {14, 0, 0}, false) ||
        !check_target_case("explicit_ios_patch", "arm-64-ios13.2.1",
                           "aarch64-apple-ios13.2.1", kPlatformIOS, {13, 2, 1}, false) ||
        !check_target_case("explicit_ios_17", "arm-64-ios17",
                           "aarch64-apple-ios17.0.0", kPlatformIOS, {17, 0, 0}, false) ||
        !check_target_case("explicit_ios_sim_14", "arm-64-ios14.0-simulator",
                           "aarch64-apple-ios14.0.0-simulator", kPlatformIOSSimulator, {14, 0, 0}, false) ||
        !check_target_case("explicit_ios_arm64e_14", "arm-64-ios14.0-arm64e",
                           "arm64e-apple-ios14.0.0", kPlatformIOS, {14, 0, 0}, false) ||
        !check_target_case("explicit_ios_x86_sim_13", "x86-64-ios13.0-simulator",
                           "x86_64-apple-ios13.0.0-simulator", kPlatformIOSSimulator, {13, 0, 0}, false) ||
        !check_target_case("explicit_macos_arm64_13_5", "arm-64-macos13.5",
                           "arm64-apple-macosx13.5.0", kPlatformMacOS, {13, 5, 0}, false) ||
        !check_target_case("explicit_macos_x86_10_15", "x86-64-macos10.15",
                           "x86_64-apple-macosx10.15.0", kPlatformMacOS, {10, 15, 0}, false)) {
        return 1;
    }

    // 3. Architecture floor clamping emits a warning and clamps up to LLVM's minimum.
    if (!check_target_case("clamp_macos_arm64", "arm-64-macos10.15",
                           "arm64-apple-macosx11.0.0", kPlatformMacOS, {11, 0, 0}, true) ||
        !check_target_case("clamp_ios_sim_arm64", "arm-64-ios13.0-simulator",
                           "aarch64-apple-ios14.0.0-simulator", kPlatformIOSSimulator, {14, 0, 0}, true) ||
        !check_target_case("clamp_ios_arm64e", "arm-64-ios13.0-arm64e",
                           "arm64e-apple-ios14.0.0", kPlatformIOS, {14, 0, 0}, true)) {
        return 1;
    }

    // 4. Environment variable fallback and Target precedence.
    {
        ScopedEnv ios_env("IPHONEOS_DEPLOYMENT_TARGET", "14.2");
        if (!check_target_case("env_ios_fallback", "arm-64-ios",
                               "aarch64-apple-ios14.2.0", kPlatformIOS, {14, 2, 0}, false) ||
            !check_target_case("env_ios_does_not_affect_macos", "arm-64-macos",
                               "arm64-apple-macosx11.0.0", kPlatformMacOS, {11, 0, 0}, false) ||
            !check_target_case("env_ios_overridden_by_target", "arm-64-ios16.0",
                               "aarch64-apple-ios16.0.0", kPlatformIOS, {16, 0, 0}, false)) {
            return 1;
        }
    }
    {
        ScopedEnv ios_env("IPHONEOS_DEPLOYMENT_TARGET", "13.0");
        if (!check_target_case("env_ios_clamp_sim", "arm-64-ios-simulator",
                               "aarch64-apple-ios14.0.0-simulator", kPlatformIOSSimulator, {14, 0, 0}, true)) {
            return 1;
        }
    }
    {
        ScopedEnv macos_env("MACOSX_DEPLOYMENT_TARGET", "13.4");
        if (!check_target_case("env_macos_fallback", "arm-64-macos",
                               "arm64-apple-macosx13.4.0", kPlatformMacOS, {13, 4, 0}, false) ||
            !check_target_case("env_macos_does_not_affect_ios", "arm-64-ios",
                               "aarch64-apple-ios15.0.0", kPlatformIOS, {15, 0, 0}, false) ||
            !check_target_case("env_macos_overridden_by_target", "arm-64-macos12.0",
                               "arm64-apple-macosx12.0.0", kPlatformMacOS, {12, 0, 0}, false)) {
            return 1;
        }
    }

    // 5. Static library with clamped target emits only one clamping warning,
    //    and standalone runtime + compile_multitarget preserve min_os_version.
    const std::string tmp = Internal::get_test_tmp_dir();
    if (Target("arm-64-macos").supported()) {
        const std::string clamped_a = tmp + "apple_deploy_clamped.a";
        Internal::ensure_no_file_exists(clamped_a);
        ImageParam in(Int(32), 1, "in");
        Var x("x");
        Func f("f_clamped_a");
        f(x) = in(x) + 1;

        ScopedErrorReporter err_scope;
        f.compile_to({{OutputFileType::static_library, clamped_a}},
                     {in}, "f_clamped_a", Target("arm-64-macos10.15-no_runtime"));
        if (err_scope.reporter.warnings.size() != 1) {
            fprintf(stderr, "Expected exactly 1 clamping warning for static library, saw %zu\n",
                    err_scope.reporter.warnings.size());
            return 1;
        }
        const std::vector<char> ar_bytes = Internal::read_entire_file(clamped_a);
        if (!check_archive_build_versions(ar_bytes, "clamped_static_lib",
                                          kPlatformMacOS, {11, 0, 0}, 1)) {
            return 1;
        }
    }

    if (Target("arm-64-ios").supported()) {
        // Explicit OS version static library must ignore a malformed env var
        // during both module codegen and archiving.
        {
            ScopedEnv bad_ios_env("IPHONEOS_DEPLOYMENT_TARGET", "notaversion");
            const std::string override_a = tmp + "apple_deploy_override.a";
            Internal::ensure_no_file_exists(override_a);
            ImageParam in(Int(32), 1, "in");
            Var x("x");
            Func f("f_override_a");
            f(x) = in(x) + 1;
            f.compile_to({{OutputFileType::static_library, override_a}},
                         {in}, "f_override_a", Target("arm-64-ios14.0-no_runtime"));
            const std::vector<char> ar_bytes = Internal::read_entire_file(override_a);
            if (!check_archive_build_versions(ar_bytes, "override_env_static_lib",
                                              kPlatformIOS, {14, 0, 0}, 1)) {
                return 1;
            }
        }

        const Target ios14("arm-64-ios14.0");
        const std::string rt_obj = tmp + "apple_deploy_rt_ios14.o";
        Internal::ensure_no_file_exists(rt_obj);
        compile_standalone_runtime(rt_obj, ios14);
        const std::vector<char> rt_bytes = Internal::read_entire_file(rt_obj);
        if (!check_macho_build_version_span(rt_bytes.data(), rt_bytes.size(),
                                            "standalone_runtime_ios14",
                                            kPlatformIOS, {14, 0, 0})) {
            return 1;
        }

        const std::string mt_lib = tmp + "apple_deploy_mt_ios14.a";
        Internal::ensure_no_file_exists(mt_lib);
        ImageParam in(Int(32), 1, "in");
        Var x("x");
        Func f("f_mt_ios14");
        f(x) = in(x) * 2;
        compile_multitarget(
            "f_mt_ios14",
            {{OutputFileType::static_library, mt_lib}},
            {Target("arm-64-ios14.0-armv84a"), ios14},
            {},
            [&](const std::string &name, const Target &t) {
                return f.compile_to_module({in}, name, t);
            });
        const std::vector<char> mt_bytes = Internal::read_entire_file(mt_lib);
        if (!check_archive_build_versions(mt_bytes, "multitarget_ios14",
                                          kPlatformIOS, {14, 0, 0}, 4)) {
            return 1;
        }

#ifdef HALIDE_WITH_EXCEPTIONS
        // Mismatched min_os_version in compile_multitarget must fail.
        {
            const std::string bad_mt = tmp + "apple_deploy_bad_mt.a";
            Internal::ensure_no_file_exists(bad_mt);
            bool threw = false;
            try {
                compile_multitarget(
                    "f_mt_bad",
                    {{OutputFileType::static_library, bad_mt}},
                    {Target("arm-64-ios16.0-armv84a"), ios14},
                    {},
                    [&](const std::string &name, const Target &t) {
                        return f.compile_to_module({in}, name, t);
                    });
            } catch (const Halide::Error &) {
                threw = true;
            }
            if (!threw) {
                fprintf(stderr, "Expected mismatched min_os_version in compile_multitarget to fail.\n");
                return 1;
            }
        }

        // Malformed deployment target environment variable must fail cleanly.
        for (const auto &bad : std::vector<std::pair<const char *, const char *>>{
                 {"IPHONEOS_DEPLOYMENT_TARGET", "notaversion"},
                 {"IPHONEOS_DEPLOYMENT_TARGET", "0"},
                 {"MACOSX_DEPLOYMENT_TARGET", "15..0"}}) {
            ScopedEnv bad_env(bad.first, bad.second);
            const Target t(std::string(bad.first) == "IPHONEOS_DEPLOYMENT_TARGET" ? "arm-64-ios-no_runtime" : "arm-64-macos-no_runtime");
            bool threw = false;
            try {
                f.compile_to_llvm_assembly(tmp + "apple_deploy_bad_env.ll", {in}, "f_bad_env", t);
            } catch (const Halide::Error &) {
                threw = true;
            }
            if (!threw) {
                fprintf(stderr, "Expected invalid %s=%s to throw Halide::Error.\n", bad.first, bad.second);
                return 1;
            }
        }
#endif
    }

    printf("Success!\n");
    return 0;
}
