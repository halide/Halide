#include "SandboxedRunner.h"

#include "ASLog.h"
#include "RemoteHook.h"
#include "TraceAnalyzer.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {
namespace {

namespace fs = std::filesystem;

// -----------------------------------------------------------------------------
// Text escaping & parsing helpers
// -----------------------------------------------------------------------------

std::string escape_line(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char ch : s) {
        switch (ch) {
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out.push_back(static_cast<char>(ch));
            break;
        }
    }
    return out;
}

std::string unescape_line(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            ++i;
            switch (s[i]) {
            case '\\':
                out.push_back('\\');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            default:
                out.push_back(s[i]);
                break;
            }
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string trim_ws(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) {
        --e;
    }
    return s.substr(b, e - b);
}

bool parse_bool_val(const std::string &v) {
    std::string t = trim_ws(v);
    return t == "1" || t == "true" || t == "TRUE" || t == "True";
}

uint64_t parse_u64_val(const std::string &v, uint64_t fallback = 0) {
    std::istringstream iss(trim_ws(v));
    iss.imbue(std::locale::classic());
    uint64_t out = fallback;
    if (!(iss >> out)) {
        return fallback;
    }
    return out;
}

double parse_double_val(const std::string &v, double fallback = 0.0) {
    const std::string t = trim_ws(v);
    if (t == "inf" || t == "+inf" || t == "Infinity") {
        return (std::numeric_limits<double>::infinity)();
    }
    if (t == "-inf" || t == "-Infinity") {
        return -(std::numeric_limits<double>::infinity)();
    }
    if (t == "nan" || t == "NaN") {
        return std::numeric_limits<double>::quiet_NaN();
    }
    std::istringstream iss(t);
    iss.imbue(std::locale::classic());
    double out = fallback;
    return (iss >> out) ? out : fallback;
}

// Extracts the raw string/scalar value of `"<key>": <val>` from a flat JSON object, or `std::nullopt` if absent.
std::optional<std::string> extract_flat_json_field(const std::string &json, const char *key) {
    const std::string quoted = std::string("\"") + key + "\"";
    size_t pos = json.find(quoted);
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    pos = json.find(':', pos + quoted.size());
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) {
        ++pos;
    }
    if (pos >= json.size()) {
        return std::nullopt;
    }
    if (json[pos] == '"') {
        ++pos;
        std::string val;
        while (pos < json.size() && json[pos] != '"') {
            if (json[pos] == '\\' && pos + 1 < json.size()) {
                val.push_back(json[pos]);
                val.push_back(json[pos + 1]);
                pos += 2;
            } else {
                val.push_back(json[pos++]);
            }
        }
        return unescape_line(val);
    }

    size_t end = pos;
    while (end < json.size() && json[end] != ',' && json[end] != '}' &&
           json[end] != '\n' && json[end] != '\r') {
        ++end;
    }
    return trim_ws(json.substr(pos, end - pos));
}

// Parses flat JSON `CandidateRunResult` payloads emitted by custom `exec_hook` scripts.
CandidateRunResult parse_minimal_json_result(const std::string &json) {
    CandidateRunResult res;
    if (auto v = extract_flat_json_field(json, "succeeded")) {
        res.succeeded = parse_bool_val(*v);
    }
    if (auto v = extract_flat_json_field(json, "timed_out")) {
        res.timed_out = parse_bool_val(*v);
    }
    if (auto v = extract_flat_json_field(json, "out_of_memory")) {
        res.out_of_memory = parse_bool_val(*v);
    }
    if (auto v = extract_flat_json_field(json, "error_message")) {
        res.error_message = *v;
    }
    if (auto v = extract_flat_json_field(json, "wall_time_ns")) {
        res.wall_time_ns = parse_double_val(*v);
    }
    if (auto v = extract_flat_json_field(json, "profiled_total_ns")) {
        res.profiled_total_ns = parse_double_val(*v);
    }
    if (auto v = extract_flat_json_field(json, "total_samples")) {
        res.total_samples = parse_u64_val(*v);
    }
    if (auto v = extract_flat_json_field(json, "memory_peak_bytes")) {
        res.memory_peak_bytes = parse_u64_val(*v);
    }
    return res;
}

bool try_read_text_file(const std::string &path, std::string *out) {
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in.is_open()) {
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
        return false;
    }
    *out = ss.str();
    return true;
}

bool try_write_text_file(const std::string &path, const std::string &content) {
    std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    return out.good();
}

// -----------------------------------------------------------------------------
// Host target JIT capability check
// -----------------------------------------------------------------------------

bool contains_case_insensitive(const std::string &haystack, const char *needle) {
    if (!needle || !*needle) {
        return false;
    }
    const size_t nlen = std::strlen(needle);
    if (haystack.size() < nlen) {
        return false;
    }
    for (size_t i = 0; i + nlen <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < nlen; ++j) {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

bool is_oom_error_text(const std::string &msg) {
    return contains_case_insensitive(msg, "out of memory") ||
           contains_case_insensitive(msg, "allocation failed") ||
           contains_case_insensitive(msg, "failed to allocate") ||
           contains_case_insensitive(msg, "cannot allocate") ||
           contains_case_insensitive(msg, "memory limit") ||
           contains_case_insensitive(msg, "halide_malloc") ||
           contains_case_insensitive(msg, "bad_alloc");
}

// Checks whether any shared library in `candidates` (or `env_override`) is loadable on this host
// without triggering Halide's `JITModule` `user_assert` / `internal_error` paths.
bool is_any_shared_lib_loadable(const char *env_override,
                                std::initializer_list<const char *> candidates) {
    auto can_load_one = [](const char *name) -> bool {
        if (!name || name[0] == '\0') {
            return false;
        }
#ifdef _WIN32
        HMODULE m = LoadLibraryA(name);
        if (m) {
            FreeLibrary(m);
            return true;
        }
        return false;
#else
        void *h = dlopen(name, RTLD_LAZY);
        if (h) {
            dlclose(h);
            return true;
        }
        return false;
#endif
    };

    if (env_override && env_override[0] != '\0') {
        const char *env_val = std::getenv(env_override);
        if (env_val && env_val[0] != '\0' && can_load_one(env_val)) {
            return true;
        }
    }
    for (const char *lib : candidates) {
        if (can_load_one(lib)) {
            return true;
        }
    }
    return false;
}

}  // namespace

bool can_host_jit_execute(const Target &target, std::string *reason_out) {
    const Target host = get_host_target();
    const Target base = target.has_unknowns() ? host : target;

    if (base.os != host.os || base.arch != host.arch || base.bits != host.bits) {
        if (reason_out) {
            *reason_out = "Target '" + base.to_string() +
                          "' cannot be JIT-executed on host '" + host.to_string() +
                          "' (OS/arch/bits mismatch; configure autoscheduler.exec_hook for remote execution)";
        }
        return false;
    }

    if (!base.supported()) {
        if (reason_out) {
            *reason_out = "Target '" + base.to_string() + "' is not supported by linked LLVM";
        }
        return false;
    }

#if !defined(__APPLE__)
    if (base.has_feature(Target::Metal)) {
        if (reason_out) {
            *reason_out = "Metal JIT execution is only supported on macOS/iOS hosts";
        }
        return false;
    }
#endif

#if !defined(_WIN32)
    if (base.has_feature(Target::D3D12Compute)) {
        if (reason_out) {
            *reason_out = "D3D12Compute JIT execution is only supported on Windows hosts";
        }
        return false;
    }
#endif

    if (base.has_feature(Target::WebGPU) &&
        !is_any_shared_lib_loadable("HL_WEBGPU_NATIVE_LIB",
                                    {"webgpu_dawn.dll", "wgpu.dll",
                                     "libwebgpu_dawn.so", "libwebgpu_dawn.dylib",
                                     "libwgpu.so", "libwgpu.dylib"})) {
        if (reason_out) {
            *reason_out = "Native WebGPU runtime library not found on host";
        }
        return false;
    }

    if (base.has_feature(Target::Vulkan) &&
        !is_any_shared_lib_loadable("HL_VK_LOADER_LIB",
                                    {"vulkan-1.dll", "libvulkan.so.1", "libvulkan.so",
                                     "libvulkan.1.dylib", "libvulkan.dylib", "libMoltenVK.dylib"})) {
        if (reason_out) {
            *reason_out = "Vulkan loader library not found on host";
        }
        return false;
    }

    auto pac_abi = [](const Target &t) -> int {
        return t.has_feature(Target::ARM64eX1) ? 2 : (t.has_feature(Target::ARM64e) ? 1 : 0);
    };
    if (pac_abi(base) != pac_abi(host)) {
        if (reason_out) {
            *reason_out = "Target '" + base.to_string() +
                          "' arm64e PAC ABI does not match host '" + host.to_string() + "'";
        }
        return false;
    }

    static constexpr Target::Feature kCpuIsaFeatures[] = {
        Target::SSE41,
        Target::AVX,
        Target::AVX2,
        Target::AVXVNNI,
        Target::FMA,
        Target::FMA4,
        Target::F16C,
        Target::AVX512,
        Target::AVX512_KNL,
        Target::AVX512_Skylake,
        Target::AVX512_Cannonlake,
        Target::AVX512_SapphireRapids,
        Target::AVX512_Zen4,
        Target::AVX512_Zen5,
        Target::AVX10_1,
        Target::X86APX,
        Target::SVE,
        Target::SVE2,
        Target::SME2,
        Target::ARMDotProd,
        Target::ARMFp16,
        Target::RVV,
        Target::VSX,
    };
    for (Target::Feature feat : kCpuIsaFeatures) {
        if (base.has_feature(feat) && !host.has_feature(feat)) {
            if (reason_out) {
                *reason_out = "Target '" + base.to_string() + "' requires CPU feature '" +
                              Target::feature_to_name(feat) + "' unsupported by host '" +
                              host.to_string() + "'";
            }
            return false;
        }
    }

    try {
        if (!host_supports_target_device(base)) {
            if (reason_out) {
                *reason_out = "Host does not support required GPU/accelerator device for target '" +
                              base.to_string() + "'";
            }
            return false;
        }
    } catch (const Halide::Error &e) {
        if (reason_out) {
            *reason_out = std::string("Device probe failed for target '") + base.to_string() +
                          "': " + e.what();
        }
        return false;
    } catch (const std::exception &e) {
        if (reason_out) {
            *reason_out = std::string("Device probe failed for target '") + base.to_string() +
                          "': " + e.what();
        }
        return false;
    }

    return true;
}

namespace {

// -----------------------------------------------------------------------------
// Windows high-resolution 1 ms timer guard & Out-of-band LLC cache scrubber
// -----------------------------------------------------------------------------

#ifdef _WIN32
class ScopedHighResTimer {
    HMODULE winmm_ = nullptr;
    using TimePeriodFn = UINT(WINAPI *)(UINT);
    TimePeriodFn end_fn_ = nullptr;
    bool active_ = false;

public:
    ScopedHighResTimer() {
        winmm_ = LoadLibraryA("winmm.dll");
        if (winmm_) {
            auto begin_fn = reinterpret_cast<TimePeriodFn>(
                reinterpret_cast<void *>(GetProcAddress(winmm_, "timeBeginPeriod")));
            end_fn_ = reinterpret_cast<TimePeriodFn>(
                reinterpret_cast<void *>(GetProcAddress(winmm_, "timeEndPeriod")));
            if (begin_fn && end_fn_) {
                active_ = (begin_fn(1) == 0);
            }
        }
    }

    ~ScopedHighResTimer() {
        if (active_ && end_fn_) {
            end_fn_(1);
        }
        if (winmm_) {
            FreeLibrary(winmm_);
        }
    }

    ScopedHighResTimer(const ScopedHighResTimer &) = delete;
    ScopedHighResTimer &operator=(const ScopedHighResTimer &) = delete;
};
#else
class ScopedHighResTimer {
public:
    ScopedHighResTimer() = default;
};
#endif

class CacheScrubber {
public:
    explicit CacheScrubber(const HardwareProfile &hw, double scrub_mult = 1.5)
        : target_words_(compute_words(hw, scrub_mult)) {
    }

    void scrub() {
        static std::mutex scrub_mtx;
        static std::vector<uint64_t> shared_buf;
        static uint64_t seed = 0x9E3779B97F4A7C15ULL;

        std::scoped_lock<std::mutex> lk(scrub_mtx);
        if (shared_buf.size() < target_words_) {
            shared_buf.resize(target_words_, 0xA5A5A5A55A5A5A5AULL);
        }
        constexpr size_t kStrideWords = 64 / sizeof(uint64_t);
        uint64_t acc = seed;
        seed += 0xBF58476D1CE4E5B9ULL;
        for (size_t i = 0; i < target_words_; i += kStrideWords) {
            shared_buf[i] ^= acc;
            acc += shared_buf[i];
        }
        volatile uint64_t sink = acc;
        (void)sink;
    }

private:
    size_t target_words_ = 0;

    static size_t compute_words(const HardwareProfile &hw, double scrub_mult) {
        if (scrub_mult <= 0.0) {
            return 0;
        }
        constexpr uint64_t kMinScrubBytes = 2ULL * 1024ULL * 1024ULL;
        constexpr uint64_t kMaxScrubBytes = 24ULL * 1024ULL * 1024ULL;
        const uint64_t scaled = static_cast<uint64_t>(
            scrub_mult * static_cast<double>(hw.cache_hierarchy.slc_or_l3_bytes));
        uint64_t target_bytes = std::clamp(scaled, kMinScrubBytes, kMaxScrubBytes);
        return static_cast<size_t>(target_bytes / sizeof(uint64_t));
    }
};

// -----------------------------------------------------------------------------
// JITUserContext with thread-safe error capture & 64-byte aligned memory cap
// -----------------------------------------------------------------------------

struct RunnerJITUserContext : public JITUserContext {
    std::mutex err_mutex;
    std::string error_msg;
    std::atomic<bool> had_error{false};
    std::atomic<bool> out_of_memory{false};

    uint64_t limit_bytes = 0;
    std::atomic<uint64_t> live_bytes{0};
    std::atomic<uint64_t> peak_bytes{0};

    struct AllocHeader {
        void *raw_ptr = nullptr;
        uint64_t size = 0;
        RunnerJITUserContext *owner = nullptr;
        uint64_t magic = 0;
    };

    static constexpr uint64_t kAllocMagic = 0x504741534D454D31ULL;

    void record_error(const char *msg) {
        if (!msg) {
            return;
        }
        const std::string text(msg);
        if (is_oom_error_text(text)) {
            out_of_memory.store(true, std::memory_order_relaxed);
        }
        {
            std::scoped_lock<std::mutex> lk(err_mutex);
            if (error_msg.size() < 4096) {
                if (!error_msg.empty() && error_msg.back() != '\n') {
                    error_msg.push_back('\n');
                }
                error_msg += text;
                while (!error_msg.empty() &&
                       (error_msg.back() == '\n' || error_msg.back() == '\r')) {
                    error_msg.pop_back();
                }
            }
        }
        had_error.store(true, std::memory_order_release);
    }

    std::string get_error_string() {
        std::scoped_lock<std::mutex> lk(err_mutex);
        return error_msg;
    }

    static void quiet_print_cb(JITUserContext *, const char *) {
        // Suppress profiler report / debug chatter on stdout during candidate runs.
    }

    static void custom_error_cb(JITUserContext *ucon, const char *msg) {
        if (ucon) {
            static_cast<RunnerJITUserContext *>(ucon)->record_error(msg);
        }
    }

    static void *custom_malloc_cb(JITUserContext *ucon, size_t size) {
        auto *self = static_cast<RunnerJITUserContext *>(ucon);
        const uint64_t req = static_cast<uint64_t>(size);

        if (self && self->limit_bytes > 0) {
            uint64_t cur = self->live_bytes.load(std::memory_order_relaxed);
            while (true) {
                if (req > self->limit_bytes || cur > self->limit_bytes - req) {
                    self->out_of_memory.store(true, std::memory_order_relaxed);
                    return nullptr;
                }
                if (self->live_bytes.compare_exchange_weak(
                        cur, cur + req,
                        std::memory_order_relaxed,
                        std::memory_order_relaxed)) {
                    break;
                }
            }
            const uint64_t updated = cur + req;
            uint64_t prev_peak = self->peak_bytes.load(std::memory_order_relaxed);
            while (updated > prev_peak &&
                   !self->peak_bytes.compare_exchange_weak(
                       prev_peak, updated,
                       std::memory_order_relaxed,
                       std::memory_order_relaxed)) {
            }
        }

        if (size > (std::numeric_limits<size_t>::max)() - 256) {
            if (self && self->limit_bytes > 0) {
                self->live_bytes.fetch_sub(req, std::memory_order_relaxed);
            }
            if (self) {
                self->out_of_memory.store(true, std::memory_order_relaxed);
            }
            return nullptr;
        }

        // Reserve 128 bytes ahead (64B header + up to 63B alignment + >=8B pre-zone)
        // and 64 bytes trailing padding so Halide's +/-8B vector overreads are safe.
        void *raw = std::malloc(size + 192);
        if (!raw) {
            if (self && self->limit_bytes > 0) {
                self->live_bytes.fetch_sub(req, std::memory_order_relaxed);
            }
            if (self) {
                self->out_of_memory.store(true, std::memory_order_relaxed);
            }
            return nullptr;
        }

        const uintptr_t base = reinterpret_cast<uintptr_t>(raw) + 64;
        const uintptr_t aligned = (base + 63u) & ~uintptr_t(63u);
        auto *hdr = reinterpret_cast<AllocHeader *>(aligned - 64);
        hdr->raw_ptr = raw;
        hdr->size = req;
        hdr->owner = self;
        hdr->magic = kAllocMagic;
        return reinterpret_cast<void *>(aligned);
    }

    static void custom_free_cb(JITUserContext *, void *ptr) {
        if (!ptr) {
            return;
        }
        const uintptr_t aligned = reinterpret_cast<uintptr_t>(ptr);
        auto *hdr = reinterpret_cast<AllocHeader *>(aligned - 64);
        if (hdr->magic == kAllocMagic) {
            RunnerJITUserContext *owner = hdr->owner;
            const uint64_t sz = hdr->size;
            void *raw = hdr->raw_ptr;
            hdr->magic = 0;
            if (owner && owner->limit_bytes > 0) {
                owner->live_bytes.fetch_sub(sz, std::memory_order_relaxed);
            }
            std::free(raw);
        } else {
            std::free(ptr);
        }
    }
};

void configure_runner_handlers(Pipeline &p, RunnerJITUserContext &ctx, uint64_t memory_limit_bytes) {
    ctx.limit_bytes = memory_limit_bytes;
    JITHandlers h;
    h.custom_print = &RunnerJITUserContext::quiet_print_cb;
    h.custom_error = &RunnerJITUserContext::custom_error_cb;
    if (memory_limit_bytes > 0) {
        h.custom_malloc = &RunnerJITUserContext::custom_malloc_cb;
        h.custom_free = &RunnerJITUserContext::custom_free_cb;
    }
    p.jit_handlers() = h;
    ctx.handlers = h;
}

bool sync_output_buffers(std::vector<Buffer<>> &outputs, RunnerJITUserContext &ctx) {
    for (Buffer<> &buf : outputs) {
        if (buf.defined() && buf.has_device_allocation()) {
            int rc = buf.device_sync();
            if (rc != 0) {
                std::string msg = "device_sync() failed with error code " + std::to_string(rc);
                ctx.record_error(msg.c_str());
                return false;
            }
        }
    }
    return !ctx.had_error.load(std::memory_order_acquire) &&
           !ctx.out_of_memory.load(std::memory_order_relaxed);
}

// RAII helper restoring halide_profiler_state::sleep_time on scope exit.
class ScopedProfilerSleepTime {
    using LockFn = void (*)(halide_profiler_state *);
    halide_profiler_state *state_ = nullptr;
    LockFn lock_fn_ = nullptr;
    LockFn unlock_fn_ = nullptr;
    int prev_sleep_us_ = 1000;

public:
    ScopedProfilerSleepTime(halide_profiler_state *state, LockFn lock_fn, LockFn unlock_fn, int sleep_us)
        : state_(state), lock_fn_(lock_fn), unlock_fn_(unlock_fn) {
        if (state_) {
            if (lock_fn_ && unlock_fn_) {
                lock_fn_(state_);
                prev_sleep_us_ = state_->sleep_time;
                state_->sleep_time = sleep_us;
                unlock_fn_(state_);
            } else {
                prev_sleep_us_ = state_->sleep_time;
                state_->sleep_time = sleep_us;
            }
        }
    }

    void enforce(int sleep_us) {
        if (state_) {
            if (lock_fn_ && unlock_fn_) {
                lock_fn_(state_);
                state_->sleep_time = sleep_us;
                unlock_fn_(state_);
            } else {
                state_->sleep_time = sleep_us;
            }
        }
    }

    ~ScopedProfilerSleepTime() {
        if (state_) {
            if (lock_fn_ && unlock_fn_) {
                lock_fn_(state_);
                state_->sleep_time = prev_sleep_us_;
                unlock_fn_(state_);
            } else {
                state_->sleep_time = prev_sleep_us_;
            }
        }
    }

    ScopedProfilerSleepTime(const ScopedProfilerSleepTime &) = delete;
    ScopedProfilerSleepTime &operator=(const ScopedProfilerSleepTime &) = delete;
};

// Raw accumulator for rolling up multiple profiler slots sharing the same Func IR name.
struct RawFuncAccum {
    std::string func_name;
    uint64_t time = 0;
    uint64_t memory_peak = 0;
    uint64_t stack_peak = 0;
    uint64_t memory_total = 0;
    uint64_t num_allocs = 0;
    uint64_t active_threads_num = 0;
    uint64_t active_threads_den = 0;
    uint64_t parallel_loops = 0;
    uint64_t parallel_tasks = 0;
    uint64_t points_required_at_root = 0;
    uint64_t points_computed = 0;
    uint64_t scalar_loads = 0;
    uint64_t vector_loads = 0;
    uint64_t gathers = 0;
    uint64_t bytes_loaded = 0;
    uint64_t scalar_stores = 0;
    uint64_t vector_stores = 0;
    uint64_t scatters = 0;
    uint64_t bytes_stored = 0;
    uint64_t realizations = 0;
    uint64_t productions = 0;
    uint64_t points_required_at_realization = 0;
    uint64_t points_required_at_production = 0;
    uint64_t points_required_inwards = 0;
    uint64_t productions_if_inwards = 0;
    uint64_t device_copy_time = 0;
    uint64_t device_copy_bytes = 0;
};

// Resolves the canonical Func IR name for profiler slot `idx` in `p`, or returns empty if out of range/unnamed.
std::string resolve_profiler_ir_name(const halide_profiler_pipeline_stats *p, int idx) {
    if (!p || idx < 0 || idx >= p->num_funcs) {
        return "";
    }
    const halide_profiler_func_stats &s = p->funcs[idx];
    if (s.ir_name && s.ir_name[0] != '\0') {
        return s.ir_name;
    }
    if (s.name && s.name[0] != '\0') {
        return s.name;
    }
    return "";
}

// Folds one `halide_profiler_func_stats` slot `f` (compute/allocation or host-device copy) into `accum_map`.
void accumulate_profiler_func_slot(const halide_profiler_pipeline_stats *p,
                                   int slot_idx,
                                   std::map<std::string, RawFuncAccum> *accum_map) {
    const halide_profiler_func_stats &f = p->funcs[slot_idx];
    if (f.kind == halide_profiler_func_kind_func ||
        f.kind == halide_profiler_func_kind_allocation) {
        const std::string key = resolve_profiler_ir_name(p, slot_idx);
        if (key.empty()) {
            return;
        }
        RawFuncAccum &a = (*accum_map)[key];
        a.func_name = key;
        a.time += f.time;
        a.memory_peak = (std::max)(a.memory_peak, f.memory_peak);
        a.stack_peak = (std::max)(a.stack_peak, f.stack_peak);
        a.memory_total += f.memory_total;
        a.num_allocs += f.num_allocs;
        a.active_threads_num += f.active_threads_numerator;
        a.active_threads_den += f.active_threads_denominator;
        a.parallel_loops += f.parallel_loops;
        a.parallel_tasks += f.parallel_tasks;
        a.points_required_at_root += f.points_required_at_root;
        a.points_computed += f.points_computed;
        a.scalar_loads += f.scalar_loads;
        a.vector_loads += f.vector_loads;
        a.gathers += f.gathers;
        a.bytes_loaded += f.bytes_loaded;
        a.scalar_stores += f.scalar_stores;
        a.vector_stores += f.vector_stores;
        a.scatters += f.scatters;
        a.bytes_stored += f.bytes_stored;
        a.realizations += f.realizations;
        a.productions += f.productions;
        a.points_required_at_realization += f.points_required_at_realization;
        a.points_required_at_production += f.points_required_at_production;
        a.points_required_inwards += f.points_required_inwards;
        a.productions_if_inwards += f.productions_if_inwards;
        return;
    }

    if (f.kind == halide_profiler_func_kind_copy_to_host ||
        f.kind == halide_profiler_func_kind_copy_to_device) {
        const std::string owner = resolve_profiler_ir_name(p, f.buffer_func_id);
        if (owner.empty()) {
            return;
        }
        RawFuncAccum &a = (*accum_map)[owner];
        if (a.func_name.empty()) {
            a.func_name = owner;
        }
        a.device_copy_time += f.time;
        a.device_copy_bytes += (f.bytes_loaded + f.bytes_stored);
    }
}

// Normalizes cumulative `RawFuncAccum` counters across `runs` and `billed_runs` into a per-run `FuncProfileMetrics`.
FuncProfileMetrics build_func_profile_metrics(const RawFuncAccum &a,
                                              uint64_t runs,
                                              uint64_t billed_runs) {
    FuncProfileMetrics m;
    m.func_name = a.func_name;
    m.time_ns = static_cast<double>(a.time) / static_cast<double>(billed_runs);
    m.memory_peak = a.memory_peak;
    m.stack_peak = a.stack_peak;
    m.memory_total = a.memory_total / runs;
    m.num_allocs = a.num_allocs / runs;
    m.avg_active_threads = a.active_threads_den > 0 ?
                               static_cast<double>(a.active_threads_num) /
                                   static_cast<double>(a.active_threads_den) :
                               1.0;
    m.parallel_loops = a.parallel_loops / runs;
    m.parallel_tasks = a.parallel_tasks / runs;
    m.points_required_at_root = a.points_required_at_root / runs;
    m.points_computed = a.points_computed / runs;
    m.scalar_loads = a.scalar_loads / runs;
    m.vector_loads = a.vector_loads / runs;
    m.gathers = a.gathers / runs;
    m.bytes_loaded = a.bytes_loaded / runs;
    m.scalar_stores = a.scalar_stores / runs;
    m.vector_stores = a.vector_stores / runs;
    m.scatters = a.scatters / runs;
    m.bytes_stored = a.bytes_stored / runs;
    m.realizations = a.realizations / runs;
    m.productions = a.productions / runs;
    m.points_required_at_realization = a.points_required_at_realization / runs;
    m.points_required_at_production = a.points_required_at_production / runs;
    m.points_required_inwards = a.points_required_inwards / runs;
    m.productions_if_inwards = a.productions_if_inwards / runs;
    m.device_copy_time_ns = static_cast<double>(a.device_copy_time) / static_cast<double>(billed_runs);
    m.device_copy_bytes = a.device_copy_bytes / runs;
    return m;
}

// Rolls up `halide_profiler_pipeline_stats` counters per Func IR name and populates `*result`.
void populate_profiler_stage_metrics(const halide_profiler_pipeline_stats *p,
                                     CandidateRunResult *result) {
    if (!p || !result) {
        return;
    }

    const uint64_t runs = static_cast<uint64_t>((std::max)(1, p->runs));
    const uint64_t billed_runs = static_cast<uint64_t>((std::max)(1, p->billed_runs));

    result->total_samples = static_cast<uint64_t>((std::max)(0, p->samples));
    result->memory_peak_bytes = (std::max)(result->memory_peak_bytes, p->memory_peak);
    result->profiled_total_ns = static_cast<double>(p->time) / static_cast<double>(billed_runs);

    std::map<std::string, RawFuncAccum> accum_map;
    for (int i = 0; i < p->num_funcs; ++i) {
        accumulate_profiler_func_slot(p, i, &accum_map);
    }
    for (const auto &[name, a] : accum_map) {
        result->func_metrics[name] = build_func_profile_metrics(a, runs, billed_runs);
    }
}

// Resolves Func `wanted_name` from `cloned_full`, checking topological slot `idx` first before scanning all Funcs.
Func find_cloned_func_by_index_or_name(Pipeline &cloned_full,
                                       size_t total_funcs,
                                       int idx,
                                       const std::string &wanted_name) {
    if (idx < 0 || static_cast<size_t>(idx) >= total_funcs) {
        return Func();
    }
    Func direct = cloned_full.get_func(static_cast<size_t>(idx));
    if (direct.defined() && direct.name() == wanted_name) {
        return direct;
    }
    for (size_t k = 0; k < total_funcs; ++k) {
        Func f = cloned_full.get_func(k);
        if (f.defined() && f.name() == wanted_name) {
            return f;
        }
    }
    return Func();
}

// Remaps `candidate` onto `sub_dag` (treating synthetic `stand_in_names` as `ComputeInline`
// while preserving any `.in(consumer)` shared-staging directives targeting consumers inside `sub_dag`).
bool remap_candidate_to_isolated_subdag(const DAGInfo &sub_dag,
                                        const std::map<std::string, std::string> &stand_in_to_orig,
                                        const ScheduleTree &candidate,
                                        ScheduleTree *sub_tree_out) {
    ScheduleTree sub_tree;
    sub_tree.funcs.reserve(sub_dag.nodes.size());
    for (const FuncNode &sub_node : sub_dag.nodes) {
        auto st_it = stand_in_to_orig.find(sub_node.name);
        if (st_it != stand_in_to_orig.end()) {
            const FuncScheduleSpec *orig = candidate.find_func(st_it->second);
            FuncScheduleSpec spec;
            spec.func_index = sub_node.topo_index;
            spec.func_name = sub_node.name;
            spec.placement = PlacementKind::ComputeInline;
            if (orig && orig->shared_stage_in.enabled &&
                sub_dag.find_node(orig->shared_stage_in.consumer_func) != nullptr) {
                spec.shared_stage_in = orig->shared_stage_in;
            }
            if (orig) {
                for (const VirtualStageSpec &vn : orig->virtual_nodes) {
                    if (vn.kind == VirtualNodeKind::WrapEdge &&
                        !vn.anchor_func.empty() && sub_dag.find_node(vn.anchor_func) != nullptr) {
                        VirtualStageSpec kept = vn;
                        std::vector<std::string> sub_cons;
                        for (const std::string &cn : vn.consumer_funcs) {
                            if (sub_dag.find_node(cn) != nullptr) {
                                sub_cons.push_back(cn);
                            }
                        }
                        if (vn.consumer_funcs.empty() || !sub_cons.empty()) {
                            kept.consumer_funcs = std::move(sub_cons);
                            spec.virtual_nodes.push_back(std::move(kept));
                        }
                    }
                }
            }
            sub_tree.funcs.push_back(std::move(spec));
            continue;
        }
        const FuncScheduleSpec *orig = candidate.find_func(sub_node.name);
        if (!orig) {
            if (sub_node.is_wrapper && sub_node.producers.empty()) {
                FuncScheduleSpec wrap_spec;
                wrap_spec.func_index = sub_node.topo_index;
                wrap_spec.func_name = sub_node.name;
                wrap_spec.placement = PlacementKind::ComputeInline;
                sub_tree.funcs.push_back(std::move(wrap_spec));
                continue;
            }
            return false;
        }
        FuncScheduleSpec spec = *orig;
        spec.func_index = sub_node.topo_index;
        if (sub_node.is_output && spec.placement != PlacementKind::ComputeRoot) {
            spec.placement = PlacementKind::ComputeRoot;
            spec.compute_at_func.clear();
            spec.compute_at_var.clear();
            spec.store_at_func.clear();
            spec.store_at_var.clear();
            spec.hoist_storage = false;
            spec.async_producer = false;
            spec.fold_storage.reset();
        } else {
            if (!spec.compute_at_func.empty() && !sub_dag.find_node(spec.compute_at_func)) {
                return false;
            }
            if (!spec.store_at_func.empty() && !sub_dag.find_node(spec.store_at_func)) {
                return false;
            }
        }
        if (!spec.compute_with_func.empty() && !sub_dag.find_node(spec.compute_with_func)) {
            spec.compute_with_func.clear();
            spec.compute_with_var.clear();
        }
        if (!spec.shared_stage_in.compute_with_peer_func.empty() &&
            !sub_dag.find_node(spec.shared_stage_in.compute_with_peer_func)) {
            spec.shared_stage_in.compute_with_peer_func.clear();
        }
        sub_tree.funcs.push_back(std::move(spec));
    }
    *sub_tree_out = std::move(sub_tree);
    return true;
}

// Extension 5 (Synthetic-Boundary Isolated Subgraph Micro-Pipeline).
// Approach: Severs upstream `sg.external_producer_indices` by synthesizing typed `ImageParam`s
//   (supporting single and Tuple outputs) wrapped in pure `Func` stand-ins with identical names
//   and estimated `root_bounds`, rewrites calls inside `sg` via `Function::substitute_calls`, and
//   stamps exact full-DAG `root_bounds` onto `sub_outputs` and `sub_dag`.
bool try_build_isolated_subpipeline(Pipeline &cloned_full,
                                    const DAGInfo &dag,
                                    const ScheduleTree &candidate,
                                    int isolated_subgraph_id,
                                    const Target &target,
                                    const HardwareProfile &hw,
                                    const PGASTuningConfig &tuning,
                                    Pipeline *sub_pipe_out,
                                    DAGInfo *sub_dag_out,
                                    ScheduleTree *sub_tree_out,
                                    std::vector<ImageParam> *boundary_params_out,
                                    std::map<std::string, std::string> *stand_in_to_orig_out = nullptr) {
    if (isolated_subgraph_id < 0 ||
        isolated_subgraph_id >= static_cast<int>(dag.subgraphs.size())) {
        return false;
    }
    const Subgraph &sg = dag.subgraphs[isolated_subgraph_id];
    if (sg.root_cut_func_indices.empty()) {
        return false;
    }
    if (!sg.external_producer_indices.empty() && !tuning.search.enable_isolated_subgraph_eval) {
        return false;
    }

    const size_t total_funcs = dag.nodes.size();
    for (int fi : sg.func_indices) {
        if (fi < 0 || static_cast<size_t>(fi) >= total_funcs || dag.nodes[fi].is_extern) {
            return false;
        }
    }

    auto clamp_est_i32 = [](int64_t v) -> Expr {
        return Expr(static_cast<int32_t>(std::clamp<int64_t>(v, -1048576, 1048576)));
    };

    std::vector<Function> cloned_outs;
    for (const Func &of : cloned_full.outputs()) {
        cloned_outs.push_back(of.function());
    }
    std::map<std::string, Function> cloned_env = build_environment(cloned_outs);

    std::vector<ImageParam> local_boundary_params;
    std::set<std::string> stand_in_orig_names;
    std::map<std::string, std::string> stand_in_to_orig;
    std::map<FunctionPtr, FunctionPtr> subst_map;

    for (int ext_idx : sg.external_producer_indices) {
        if (ext_idx < 0 || static_cast<size_t>(ext_idx) >= total_funcs) {
            return false;
        }
        const FuncNode &ext_node = dag.nodes[ext_idx];
        if (ext_node.is_extern || ext_node.output_types.empty()) {
            return false;
        }
        auto env_it = cloned_env.find(ext_node.name);
        if (env_it == cloned_env.end()) {
            return false;
        }
        const Function &ext_fn = env_it->second;
        const int ndims = ext_fn.dimensions();
        std::vector<Var> p_vars;
        p_vars.reserve(static_cast<size_t>(ndims));
        for (const std::string &an : ext_fn.args()) {
            p_vars.emplace_back(an);
        }

        std::vector<Expr> tuple_vals;
        tuple_vals.reserve(ext_node.output_types.size());
        for (size_t t = 0; t < ext_node.output_types.size(); ++t) {
            ImageParam im(ext_node.output_types[t], ndims,
                          "pg_ext_" + std::to_string(ext_idx) + "_" + std::to_string(t));
            for (int d = 0; d < ndims && static_cast<size_t>(d) < ext_node.root_bounds.size(); ++d) {
                im.dim(d).set_estimate(clamp_est_i32(ext_node.root_bounds[d].min_est),
                                       clamp_est_i32((std::max)(int64_t{1}, ext_node.root_bounds[d].extent_est)));
            }
            tuple_vals.push_back(im(p_vars));
            local_boundary_params.push_back(std::move(im));
        }

        Func stand_in(ext_node.name);
        if (tuple_vals.size() == 1) {
            stand_in(p_vars) = tuple_vals[0];
        } else {
            stand_in(p_vars) = Tuple(tuple_vals);
        }
        subst_map.emplace(ext_fn.get_contents(), stand_in.function().get_contents());
        stand_in_orig_names.insert(ext_node.name);
        stand_in_to_orig[stand_in.name()] = ext_node.name;
    }

    if (!subst_map.empty()) {
        for (auto &[fname, fn_obj] : cloned_env) {
            if (!stand_in_orig_names.count(fname)) {
                fn_obj.substitute_calls(subst_map);
            }
        }
    }

    std::vector<Func> sub_outputs;
    sub_outputs.reserve(sg.root_cut_func_indices.size());
    for (int idx : sg.root_cut_func_indices) {
        if (idx < 0 || static_cast<size_t>(idx) >= total_funcs) {
            return false;
        }
        auto out_it = cloned_env.find(dag.nodes[idx].name);
        if (out_it == cloned_env.end() || !out_it->second.get_contents().defined()) {
            return false;
        }
        Func matched(out_it->second);
        const FuncNode &cut_node = dag.nodes[idx];
        const auto &m_args = matched.args();
        for (size_t d = 0; d < m_args.size() && d < cut_node.root_bounds.size(); ++d) {
            matched.set_estimate(m_args[d],
                                 clamp_est_i32(cut_node.root_bounds[d].min_est),
                                 clamp_est_i32((std::max)(int64_t{1}, cut_node.root_bounds[d].extent_est)));
        }
        sub_outputs.push_back(matched);
    }

    Pipeline sub_pipe(sub_outputs);
    DAGInfo sub_dag = analyze_dag(sub_pipe, target, hw, tuning);
    for (FuncNode &sn : sub_dag.nodes) {
        auto st_it = stand_in_to_orig.find(sn.name);
        const std::string &lookup_n = (st_it != stand_in_to_orig.end()) ? st_it->second : sn.name;
        if (const FuncNode *orig_n = dag.find_node(lookup_n)) {
            if (orig_n->root_bounds.size() == sn.root_bounds.size()) {
                sn.root_bounds = orig_n->root_bounds;
                sn.estimated_root_points = orig_n->estimated_root_points;
                sn.estimated_root_bytes = orig_n->estimated_root_bytes;
            }
        }
    }

    ScheduleTree sub_tree;
    if (!remap_candidate_to_isolated_subdag(sub_dag, stand_in_to_orig, candidate, &sub_tree)) {
        return false;
    }

    *sub_pipe_out = std::move(sub_pipe);
    *sub_dag_out = std::move(sub_dag);
    *sub_tree_out = std::move(sub_tree);
    if (boundary_params_out != nullptr) {
        *boundary_params_out = std::move(local_boundary_params);
    }
    if (stand_in_to_orig_out != nullptr) {
        *stand_in_to_orig_out = std::move(stand_in_to_orig);
    }
    return true;
}

// -----------------------------------------------------------------------------
// Out-of-process worker location, request serialization, and process execution
// -----------------------------------------------------------------------------

std::string get_plugin_directory() {
#ifdef _WIN32
    HMODULE hm = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&get_plugin_directory),
                           &hm) &&
        hm != nullptr) {
        char buf[4096];
        DWORD len = GetModuleFileNameA(hm, buf, static_cast<DWORD>(sizeof(buf)));
        if (len > 0 && len < sizeof(buf)) {
            fs::path p(std::string(buf, len));
            return p.parent_path().string();
        }
    }
#else
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void *>(&get_plugin_directory), &info) != 0 &&
        info.dli_fname != nullptr) {
        fs::path p(info.dli_fname);
        return p.parent_path().string();
    }
#endif
    return "";
}

std::string get_host_executable_directory() {
#ifdef _WIN32
    char buf[4096];
    DWORD len = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    if (len > 0 && len < sizeof(buf)) {
        return fs::path(std::string(buf, len)).parent_path().string();
    }
#endif
    std::string prog = running_program_name();
    if (!prog.empty()) {
        return fs::path(prog).parent_path().string();
    }
    return "";
}

std::string locate_worker_executable(const PGASOptions &options) {
#ifdef _WIN32
    constexpr const char *kWorkerExe = "halide_pgas_worker.exe";
#else
    constexpr const char *kWorkerExe = "halide_pgas_worker";
#endif

    auto check_candidate = [](const fs::path &p) -> std::string {
        std::error_code ec;
        if (!p.empty() && fs::exists(p, ec) && !fs::is_directory(p, ec)) {
            return p.lexically_normal().string();
        }
        return "";
    };

    if (!options.worker_path.empty()) {
        std::string found = check_candidate(fs::path(options.worker_path));
        if (!found.empty()) {
            return found;
        }
    }

    std::string env_worker = get_env_variable("HL_PGAS_WORKER");
    if (!env_worker.empty()) {
        std::string found = check_candidate(fs::path(env_worker));
        if (!found.empty()) {
            return found;
        }
    }

    const std::string plugin_dir_str = get_plugin_directory();
    if (!plugin_dir_str.empty()) {
        const fs::path pdir(plugin_dir_str);
        const std::string leaf = pdir.filename().string();

        const std::vector<fs::path> search_paths = {
            pdir / kWorkerExe,
            pdir / ".." / "bin" / kWorkerExe,
            pdir / ".." / ".." / "bin" / kWorkerExe,
            pdir / ".." / ".." / ".." / "bin" / kWorkerExe,
            pdir / ".." / ".." / ".." / ".." / "bin" / leaf / kWorkerExe,
        };
        for (const fs::path &cand : search_paths) {
            std::string found = check_candidate(cand);
            if (!found.empty()) {
                return found;
            }
        }
    }

    const std::string exe_dir_str = get_host_executable_directory();
    if (!exe_dir_str.empty()) {
        const fs::path edir(exe_dir_str);
        for (const fs::path &cand : {edir / kWorkerExe, edir / ".." / "bin" / kWorkerExe}) {
            std::string found = check_candidate(cand);
            if (!found.empty()) {
                return found;
            }
        }
    }

    return check_candidate(fs::current_path() / kWorkerExe);
}

// Encodes a constant scalar `Expr` as `i:<int64>`, `u:<uint64>`, or `f:<double>` for the worker wire protocol.
std::optional<std::string> encode_const_expr(const Expr &e) {
    if (!e.defined()) {
        return std::nullopt;
    }
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(17);
    if (auto vi = as_const_int(e)) {
        oss << "i:" << *vi;
        return oss.str();
    }
    if (auto vu = as_const_uint(e)) {
        oss << "u:" << *vu;
        return oss.str();
    }
    if (auto vf = as_const_float(e)) {
        oss << "f:" << *vf;
        return oss.str();
    }
    return std::nullopt;
}

// Appends `param.*` constraints, estimates, and bound scalar values onto `oss` because `.hlpipe` omits external Parameter metadata.
void serialize_parameter_records(const std::map<std::string, Parameter> &ext_params,
                                 std::ostream &oss) {
    for (const auto &[pname, param] : ext_params) {
        if (!param.defined()) {
            continue;
        }
        const std::string ep = escape_line(pname);
        if (param.is_buffer()) {
            if (param.host_alignment() > 0) {
                oss << "param.buf_align." << ep << "=" << param.host_alignment() << "\n";
            }
            const Buffer<void> bound_buf = param.buffer();
            for (int d = 0; d < param.dimensions(); ++d) {
                auto mc = as_const_int(param.min_constraint(d));
                auto ec = as_const_int(param.extent_constraint(d));
                auto sc = as_const_int(param.stride_constraint(d));
                auto me = as_const_int(param.min_constraint_estimate(d));
                auto ee = as_const_int(param.extent_constraint_estimate(d));
                if (!me && bound_buf.defined() && d < bound_buf.dimensions()) {
                    me = bound_buf.dim(d).min();
                }
                if (!ee && bound_buf.defined() && d < bound_buf.dimensions()) {
                    ee = bound_buf.dim(d).extent();
                }
                if (mc || ec || sc || me || ee) {
                    oss << "param.buf_dim." << ep << "." << d << "="
                        << (mc ? 1 : 0) << "," << (mc ? *mc : 0) << ","
                        << (ec ? 1 : 0) << "," << (ec ? *ec : 0) << ","
                        << (sc ? 1 : 0) << "," << (sc ? *sc : 0) << ","
                        << (me ? 1 : 0) << "," << (me ? *me : 0) << ","
                        << (ee ? 1 : 0) << "," << (ee ? *ee : 0) << "\n";
                }
            }
            continue;
        }

        if (param.has_scalar_value()) {
            if (auto enc = encode_const_expr(param.scalar_expr())) {
                oss << "param.scalar_val." << ep << "=" << *enc << "\n";
            }
        }
        if (auto enc = encode_const_expr(param.estimate())) {
            oss << "param.scalar_est." << ep << "=" << *enc << "\n";
        }
        if (auto enc = encode_const_expr(param.min_value())) {
            oss << "param.scalar_min." << ep << "=" << *enc << "\n";
        }
        if (auto enc = encode_const_expr(param.max_value())) {
            oss << "param.scalar_max." << ep << "=" << *enc << "\n";
        }
    }
}

// Serializes a `pgas_worker_request_v1` payload for evaluating `candidate` inside `halide_pgas_worker`.
std::string serialize_worker_request(const Target &target,
                                     const HardwareProfile &hw,
                                     const PGASOptions &options,
                                     bool collect_profile_counters,
                                     int isolated_subgraph_id,
                                     const ScheduleTree &candidate,
                                     const std::map<std::string, Parameter> &ext_params) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(17);

    const Target resolved_target = target.has_unknowns() ? get_host_target() : target;
    oss << "pgas_worker_request_v1\n";
    oss << "target=" << escape_line(resolved_target.to_string()) << "\n";
    oss << "collect_profile_counters=" << (collect_profile_counters ? 1 : 0) << "\n";
    oss << "isolated_subgraph_id=" << isolated_subgraph_id << "\n";

    oss << "opt.schedule_mode=" << static_cast<int>(options.schedule_mode) << "\n";
    oss << "opt.hw_profile_path=" << escape_line(options.hw_profile_path) << "\n";
    oss << "opt.config_path=" << escape_line(options.config_path) << "\n";
    oss << "opt.tuning_json=" << escape_line(options.tuning.to_json()) << "\n";
    oss << "opt.budget_sec=" << options.budget_sec << "\n";
    oss << "opt.profile_runs=" << options.profile_runs << "\n";
    oss << "opt.warmup_runs=" << options.warmup_runs << "\n";
    oss << "opt.num_candidates=" << options.num_candidates << "\n";
    oss << "opt.input_spec=" << escape_line(options.input_spec) << "\n";
    oss << "opt.cache_dir=" << escape_line(options.cache_dir) << "\n";
    oss << "opt.strict_determinism=" << (options.strict_determinism ? 1 : 0) << "\n";
    oss << "opt.seed=" << options.seed << "\n";
    oss << "opt.memory_limit_bytes=" << options.memory_limit_bytes << "\n";

    oss << "hw_json=" << escape_line(hw.to_json()) << "\n";
    oss << "candidate_tree=" << escape_line(candidate.serialize_text()) << "\n";
    serialize_parameter_records(ext_params, oss);
    return oss.str();
}

// Serializes a multi-candidate `pgas_worker_request_v1` batch request starting at `candidates[start_idx]`.
std::string serialize_worker_batch_request(
    const Target &target,
    const HardwareProfile &hw,
    const PGASOptions &options,
    bool collect_profile_counters,
    int isolated_subgraph_id,
    double worker_deadline_sec,
    const std::vector<ScheduleTree> &candidates,
    size_t start_idx,
    const std::map<std::string, Parameter> &ext_params) {
    const std::string base = serialize_worker_request(
        target, hw, options, collect_profile_counters, isolated_subgraph_id,
        candidates[start_idx], ext_params);
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(17);
    oss << base;
    oss << "batch_mode=1\n";
    oss << "worker_deadline_sec=" << worker_deadline_sec << "\n";
    for (size_t i = start_idx + 1; i < candidates.size(); ++i) {
        oss << "candidate_tree=" << escape_line(candidates[i].serialize_text()) << "\n";
    }
    return oss.str();
}

// Parses incrementally flushed `===PGAS_BATCH_ITEM <rel_idx>===` blocks from `res_path` into `out_results` and `completed_mask`.
void parse_batch_results_file(const std::string &res_path,
                              size_t start_idx,
                              size_t total_count,
                              std::vector<CandidateRunResult> &out_results,
                              std::vector<bool> &completed_mask) {
    std::string text;
    if (!try_read_text_file(res_path, &text) || text.empty()) {
        return;
    }
    constexpr const char *kBeginPrefix = "===PGAS_BATCH_ITEM ";
    constexpr const char *kEndMarker = "===PGAS_BATCH_END===";
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t b = text.find(kBeginPrefix, pos);
        if (b == std::string::npos) {
            break;
        }
        const size_t line_end = text.find('\n', b);
        if (line_end == std::string::npos) {
            break;
        }
        std::string header = text.substr(b + std::strlen(kBeginPrefix),
                                         line_end - (b + std::strlen(kBeginPrefix)));
        const size_t eq_end = header.find("===");
        if (eq_end != std::string::npos) {
            header = header.substr(0, eq_end);
        }
        int rel_idx = -1;
        {
            std::istringstream hss(header);
            if (!(hss >> rel_idx)) {
                rel_idx = -1;
            }
        }
        const size_t e = text.find(kEndMarker, line_end + 1);
        if (e == std::string::npos) {
            break;
        }
        const std::string block = text.substr(line_end + 1, e - (line_end + 1));
        if (rel_idx >= 0 && (start_idx + static_cast<size_t>(rel_idx)) < total_count) {
            const size_t global_idx = start_idx + static_cast<size_t>(rel_idx);
            out_results[global_idx] = CandidateRunResult::deserialize_text(block);
            completed_mask[global_idx] = true;
        }
        pos = e + std::strlen(kEndMarker);
    }
}

struct ScopedTempFile {
    std::string path;

    ScopedTempFile(const std::string &prefix, const std::string &suffix)
        : path(file_make_temp(prefix, suffix)) {
    }

    ~ScopedTempFile() {
        if (!path.empty()) {
            std::error_code ec;
            fs::remove(fs::path(path), ec);
        }
    }

    ScopedTempFile(const ScopedTempFile &) = delete;
    ScopedTempFile &operator=(const ScopedTempFile &) = delete;
};

#ifdef _WIN32

struct UniqueWinHandle {
    HANDLE h = nullptr;

    UniqueWinHandle() = default;
    explicit UniqueWinHandle(HANDLE handle)
        : h(handle) {
    }

    ~UniqueWinHandle() {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }

    UniqueWinHandle(const UniqueWinHandle &) = delete;
    UniqueWinHandle &operator=(const UniqueWinHandle &) = delete;

    UniqueWinHandle(UniqueWinHandle &&other) noexcept
        : h(other.h) {
        other.h = nullptr;
    }

    UniqueWinHandle &operator=(UniqueWinHandle &&other) noexcept {
        if (this != &other) {
            if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
            h = other.h;
            other.h = nullptr;
        }
        return *this;
    }
};

// Quotes `arg` according to Win32 CommandLineToArgvW backslash/quote escaping rules.
std::string quote_win32_arg(const std::string &arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
        return arg;
    }
    std::string out = "\"";
    for (size_t i = 0; i < arg.size();) {
        size_t num_backslashes = 0;
        while (i < arg.size() && arg[i] == '\\') {
            ++i;
            ++num_backslashes;
        }
        if (i == arg.size()) {
            out.append(num_backslashes * 2, '\\');
            break;
        }
        if (arg[i] == '"') {
            out.append(num_backslashes * 2 + 1, '\\');
            out.push_back('"');
            ++i;
        } else {
            out.append(num_backslashes, '\\');
            out.push_back(arg[i]);
            ++i;
        }
    }
    out.push_back('"');
    return out;
}

// Creates a Win32 JobObject enforcing kill-on-close, silent unhandled-exception exit, and optional commit memory cap.
UniqueWinHandle create_worker_job_object(uint64_t memory_limit_bytes) {
    UniqueWinHandle job(CreateJobObjectA(nullptr, nullptr));
    if (job.h == nullptr) {
        return job;
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    if (memory_limit_bytes > 0) {
        // Reserve commit headroom so Halide.dll + LLVM ORC can JIT-compile while custom_malloc caps buffer bytes.
        constexpr uint64_t kJitHeadroomBytes = 512ULL * 1024ULL * 1024ULL;
        const uint64_t proc_cap = memory_limit_bytes + kJitHeadroomBytes;
        const uint64_t size_t_max = static_cast<uint64_t>((std::numeric_limits<SIZE_T>::max)());
        jeli.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        jeli.ProcessMemoryLimit = static_cast<SIZE_T>((std::min)(proc_cap, size_t_max));
    }
    SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    return job;
}

// Builds a failed `CandidateRunResult` from an abnormal Win32 worker exit code when no result file was written.
CandidateRunResult format_win32_worker_crash_result(DWORD exit_code) {
    CandidateRunResult res;
    if (exit_code == 77u) {
        res.timed_out = true;
        res.error_message = "Worker per-candidate watchdog timed out";
        return res;
    }
    // STATUS_NO_MEMORY (0xC0000017) or STATUS_COMMITMENT_LIMIT (0xC000012D)
    if (exit_code == 0xC0000017u || exit_code == 0xC000012Du) {
        res.out_of_memory = true;
    }
    std::ostringstream err;
    err << "Worker crashed or OOM with exit code 0x" << std::hex << exit_code
        << " (" << std::dec << exit_code << ")";
    res.error_message = err.str();
    return res;
}

// Spawns `worker_bin` inside a memory-bounded Win32 JobObject and deserializes `res_path` or reports timeout/crash/OOM.
CandidateRunResult spawn_worker_process(const std::string &worker_bin,
                                        const std::string &hlpipe_path,
                                        const std::string &req_path,
                                        const std::string &res_path,
                                        uint64_t memory_limit_bytes,
                                        double timeout_sec) {
    UniqueWinHandle job = create_worker_job_object(memory_limit_bytes);

    const std::string cmdline = quote_win32_arg(worker_bin) + " " +
                                quote_win32_arg(hlpipe_path) + " " +
                                quote_win32_arg(req_path) + " " +
                                quote_win32_arg(res_path);
    std::vector<char> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back('\0');

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    const BOOL created = CreateProcessA(
        worker_bin.c_str(),
        cmd_buf.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_SUSPENDED | CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);
    if (!created) {
        CandidateRunResult res;
        res.error_message = "CreateProcessA failed for '" + worker_bin +
                            "' (Win32 error " + std::to_string(GetLastError()) + ")";
        return res;
    }

    UniqueWinHandle proc_handle(pi.hProcess);
    UniqueWinHandle thread_handle(pi.hThread);

    if (job.h != nullptr) {
        AssignProcessToJobObject(job.h, proc_handle.h);
    }
    ResumeThread(thread_handle.h);

    const DWORD timeout_ms =
        (timeout_sec > 0.0) ?
            static_cast<DWORD>(std::clamp(timeout_sec * 1000.0, 10.0, 3600000.0)) :
            INFINITE;

    if (WaitForSingleObject(proc_handle.h, timeout_ms) == WAIT_TIMEOUT) {
        if (job.h != nullptr) {
            TerminateJobObject(job.h, 1);
        }
        TerminateProcess(proc_handle.h, 1);
        WaitForSingleObject(proc_handle.h, 2000);

        CandidateRunResult res;
        res.timed_out = true;
        res.error_message = "Worker timed out after " + std::to_string(timeout_sec) + " s";
        return res;
    }

    DWORD exit_code = 0;
    GetExitCodeProcess(proc_handle.h, &exit_code);

    std::string res_text;
    if (try_read_text_file(res_path, &res_text) && !trim_ws(res_text).empty()) {
        return CandidateRunResult::deserialize_text(res_text);
    }
    return format_win32_worker_crash_result(exit_code);
}

#else  // POSIX

// Child-side `fork()` entrypoint: isolates process group, disables core dumps, sets `RLIMIT_AS`, and execs `worker_bin`.
[[noreturn]] void exec_sandboxed_worker_child(const std::string &worker_bin,
                                              const std::string &hlpipe_path,
                                              const std::string &req_path,
                                              const std::string &res_path,
                                              uint64_t memory_limit_bytes) {
    setpgid(0, 0);

    struct rlimit core_rl{};
    core_rl.rlim_cur = 0;
    core_rl.rlim_max = 0;
    setrlimit(RLIMIT_CORE, &core_rl);

#if defined(__linux__) && !defined(HALIDE_INTERNAL_USING_ASAN)
    if (memory_limit_bytes > 0) {
        // Reserve virtual address space for shared libraries, thread stacks, and LLVM JIT.
        constexpr uint64_t kVasHeadroomBytes = 2048ULL * 1024ULL * 1024ULL;
        const uint64_t target_vas = memory_limit_bytes + kVasHeadroomBytes;
        struct rlimit as_rl{};
        if (getrlimit(RLIMIT_AS, &as_rl) == 0) {
            const rlim_t req_lim = static_cast<rlim_t>(target_vas);
            if (as_rl.rlim_max == RLIM_INFINITY || req_lim < as_rl.rlim_max) {
                as_rl.rlim_cur = req_lim;
                setrlimit(RLIMIT_AS, &as_rl);
            }
        }
    }
#else
    (void)memory_limit_bytes;
#endif

    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        if (devnull > 2) {
            close(devnull);
        }
    }

    char *argv_exec[] = {
        const_cast<char *>(worker_bin.c_str()),
        const_cast<char *>(hlpipe_path.c_str()),
        const_cast<char *>(req_path.c_str()),
        const_cast<char *>(res_path.c_str()),
        nullptr,
    };
    execv(worker_bin.c_str(), argv_exec);
    _exit(127);
}

// Polls `waitpid(pid, ...)` up to `timeout_sec`; kills `-pid` and returns false if the deadline expires.
bool wait_for_worker_with_timeout(pid_t pid, double timeout_sec, int *status_out) {
    const auto start = std::chrono::steady_clock::now();
    int sleep_ms = 1;

    while (true) {
        const pid_t w = waitpid(pid, status_out, WNOHANG);
        if (w == pid || (w < 0 && errno != EINTR)) {
            return true;
        }

        if (timeout_sec > 0.0) {
            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (elapsed >= timeout_sec) {
                kill(-pid, SIGKILL);
                kill(pid, SIGKILL);
                while (waitpid(pid, status_out, 0) < 0 && errno == EINTR) {
                }
                return false;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        if (sleep_ms < 5) {
            ++sleep_ms;
        }
    }
}

// Builds a failed `CandidateRunResult` from a POSIX `waitpid` status when no result file was written.
CandidateRunResult format_posix_worker_crash_result(int status, uint64_t memory_limit_bytes) {
    CandidateRunResult res;
    if (WIFSIGNALED(status)) {
        const int sig = WTERMSIG(status);
        res.error_message = "Worker terminated by signal " + std::to_string(sig);
        if (memory_limit_bytes > 0 && (sig == SIGABRT || sig == SIGKILL || sig == SIGSEGV)) {
            res.out_of_memory = true;
        }
    } else if (WIFEXITED(status)) {
        if (WEXITSTATUS(status) == 77) {
            res.timed_out = true;
            res.error_message = "Worker per-candidate watchdog timed out";
            return res;
        }
        res.error_message = "Worker exited with status " + std::to_string(WEXITSTATUS(status)) +
                            " without writing result";
    } else {
        res.error_message = "Worker exited abnormally";
    }
    return res;
}

// Forks and executes `worker_bin` with resource limits, deserializing `res_path` or reporting timeout/signal/OOM.
CandidateRunResult spawn_worker_process(const std::string &worker_bin,
                                        const std::string &hlpipe_path,
                                        const std::string &req_path,
                                        const std::string &res_path,
                                        uint64_t memory_limit_bytes,
                                        double timeout_sec) {
    const pid_t pid = fork();
    if (pid < 0) {
        CandidateRunResult res;
        res.error_message = std::string("fork() failed: ") + std::strerror(errno);
        return res;
    }
    if (pid == 0) {
        exec_sandboxed_worker_child(worker_bin, hlpipe_path, req_path, res_path, memory_limit_bytes);
    }

    int status = 0;
    if (!wait_for_worker_with_timeout(pid, timeout_sec, &status)) {
        CandidateRunResult res;
        res.timed_out = true;
        res.error_message = "Worker timed out after " + std::to_string(timeout_sec) + " s";
        return res;
    }

    std::string res_text;
    if (try_read_text_file(res_path, &res_text) && !trim_ws(res_text).empty()) {
        return CandidateRunResult::deserialize_text(res_text);
    }
    return format_posix_worker_crash_result(status, memory_limit_bytes);
}

#endif

// Non-blocking handle for a wave-synchronized `halide_pgas_worker` process (Extension 5).
#ifdef _WIN32
struct WaveWorkerProcess {
    UniqueWinHandle job;
    UniqueWinHandle proc;
    bool spawn_failed = false;
    std::string spawn_error;
    DWORD exit_code = 0;
    bool exited = false;

    bool start(const std::string &worker_bin,
               const std::string &hlpipe_path,
               const std::string &req_path,
               const std::string &res_path,
               const std::string &compiled_path,
               const std::string &go_path,
               uint64_t memory_limit_bytes) {
        job = create_worker_job_object(memory_limit_bytes);
        const std::string cmdline = quote_win32_arg(worker_bin) + " " +
                                    quote_win32_arg(hlpipe_path) + " " +
                                    quote_win32_arg(req_path) + " " +
                                    quote_win32_arg(res_path) + " " +
                                    quote_win32_arg(compiled_path) + " " +
                                    quote_win32_arg(go_path);
        std::vector<char> cmd_buf(cmdline.begin(), cmdline.end());
        cmd_buf.push_back('\0');
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessA(worker_bin.c_str(), cmd_buf.data(), nullptr, nullptr, FALSE,
                            CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            spawn_failed = true;
            exited = true;
            spawn_error = "CreateProcessA failed (Win32 error " + std::to_string(GetLastError()) + ")";
            return false;
        }
        proc = UniqueWinHandle(pi.hProcess);
        UniqueWinHandle th(pi.hThread);
        if (job.h != nullptr) {
            AssignProcessToJobObject(job.h, proc.h);
        }
        ResumeThread(th.h);
        return true;
    }

    bool poll_exited() {
        if (exited) {
            return true;
        }
        if (proc.h == nullptr) {
            exited = true;
            return true;
        }
        if (WaitForSingleObject(proc.h, 0) == WAIT_OBJECT_0) {
            GetExitCodeProcess(proc.h, &exit_code);
            exited = true;
            return true;
        }
        return false;
    }

    bool wait_with_timeout(double timeout_sec) {
        if (exited) {
            return true;
        }
        const DWORD ms = static_cast<DWORD>(std::clamp(timeout_sec * 1000.0, 10.0, 3600000.0));
        if (WaitForSingleObject(proc.h, ms) == WAIT_OBJECT_0) {
            GetExitCodeProcess(proc.h, &exit_code);
            exited = true;
            return true;
        }
        terminate();
        return false;
    }

    void terminate() {
        if (exited || proc.h == nullptr) {
            return;
        }
        if (job.h != nullptr) {
            TerminateJobObject(job.h, 1);
        }
        TerminateProcess(proc.h, 1);
        WaitForSingleObject(proc.h, 1000);
        GetExitCodeProcess(proc.h, &exit_code);
        exited = true;
    }

    CandidateRunResult crash_result(uint64_t) const {
        if (spawn_failed) {
            CandidateRunResult r;
            r.error_message = spawn_error;
            return r;
        }
        return format_win32_worker_crash_result(exit_code);
    }

    ~WaveWorkerProcess() {
        terminate();
    }
};
#else
struct WaveWorkerProcess {
    pid_t pid = -1;
    bool spawn_failed = false;
    std::string spawn_error;
    int status = 0;
    bool exited = false;

    bool start(const std::string &worker_bin,
               const std::string &hlpipe_path,
               const std::string &req_path,
               const std::string &res_path,
               const std::string &compiled_path,
               const std::string &go_path,
               uint64_t memory_limit_bytes) {
        pid = fork();
        if (pid < 0) {
            spawn_failed = true;
            exited = true;
            spawn_error = std::string("fork() failed: ") + std::strerror(errno);
            return false;
        }
        if (pid == 0) {
            setpgid(0, 0);
            struct rlimit core_rl{};
            setrlimit(RLIMIT_CORE, &core_rl);
#if defined(__linux__) && !defined(HALIDE_INTERNAL_USING_ASAN)
            if (memory_limit_bytes > 0) {
                constexpr uint64_t kVasHeadroomBytes = 2048ULL * 1024ULL * 1024ULL;
                const uint64_t target_vas = memory_limit_bytes + kVasHeadroomBytes;
                struct rlimit as_rl{};
                if (getrlimit(RLIMIT_AS, &as_rl) == 0) {
                    const rlim_t req_lim = static_cast<rlim_t>(target_vas);
                    if (as_rl.rlim_max == RLIM_INFINITY || req_lim < as_rl.rlim_max) {
                        as_rl.rlim_cur = req_lim;
                        setrlimit(RLIMIT_AS, &as_rl);
                    }
                }
            }
#else
            (void)memory_limit_bytes;
#endif
            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                if (devnull > 2) {
                    close(devnull);
                }
            }
            char *argv_exec[] = {
                const_cast<char *>(worker_bin.c_str()),
                const_cast<char *>(hlpipe_path.c_str()),
                const_cast<char *>(req_path.c_str()),
                const_cast<char *>(res_path.c_str()),
                const_cast<char *>(compiled_path.c_str()),
                const_cast<char *>(go_path.c_str()),
                nullptr,
            };
            execv(worker_bin.c_str(), argv_exec);
            _exit(127);
        }
        return true;
    }

    bool poll_exited() {
        if (exited || pid <= 0) {
            exited = true;
            return true;
        }
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno != EINTR)) {
            exited = true;
            return true;
        }
        return false;
    }

    bool wait_with_timeout(double timeout_sec) {
        if (exited || pid <= 0) {
            exited = true;
            return true;
        }
        if (wait_for_worker_with_timeout(pid, timeout_sec, &status)) {
            exited = true;
            return true;
        }
        exited = true;
        return false;
    }

    void terminate() {
        if (exited || pid <= 0) {
            return;
        }
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        exited = true;
    }

    CandidateRunResult crash_result(uint64_t memory_limit_bytes) const {
        if (spawn_failed) {
            CandidateRunResult r;
            r.error_message = spawn_error;
            return r;
        }
        return format_posix_worker_crash_result(status, memory_limit_bytes);
    }

    ~WaveWorkerProcess() {
        terminate();
    }
};
#endif

bool has_signal_token(const std::string &path, const char *token) {
    std::string txt;
    return try_read_text_file(path, &txt) && txt.find(token) != std::string::npos;
}

// Extension 5: Compiles waves of `max_workers` candidates concurrently in isolated OS processes,
// synchronizes at a wave barrier so 100% of LLVM JIT activity finishes, and then releases one
// worker at a time to execute calibrated timing epochs with zero CPU/LLC/GPU contention and 1x VRAM.
void evaluate_batch_parallel_waves(const std::string &worker_bin,
                                   const std::string &hlpipe_path,
                                   const std::vector<ScheduleTree> &candidates,
                                   const Target &target,
                                   const HardwareProfile &hw,
                                   const PGASOptions &options,
                                   bool collect_profile_counters,
                                   int isolated_subgraph_id,
                                   int max_workers,
                                   const std::map<std::string, Parameter> &ext_params,
                                   BudgetTimer &batch_timer,
                                   std::vector<CandidateRunResult> *results_out) {
    const size_t total = candidates.size();
    std::vector<bool> completed(total, false);
    const SearchTuningConfig &stune = options.tuning.search;

    struct WaveSlot {
        ScopedTempFile req_file{"pgas_wreq_", ".txt"};
        ScopedTempFile res_file{"pgas_wres_", ".txt"};
        ScopedTempFile compiled_file{"pgas_wcmp_", ".txt"};
        ScopedTempFile go_file{"pgas_wgo_", ".txt"};
        WaveWorkerProcess proc;
        bool timed_out_compile = false;
    };

    for (size_t base = 0; base < total && !batch_timer.expired(1.0);) {
        const size_t wave_len = (std::min)(static_cast<size_t>(max_workers), total - base);
        std::vector<std::unique_ptr<WaveSlot>> slots;
        slots.reserve(wave_len);

        const double wave_rem = batch_timer.remaining_sec();
        const double soft_deadline = (std::max)(1.0, wave_rem - 0.3);

        for (size_t w = 0; w < wave_len; ++w) {
            auto slot = std::make_unique<WaveSlot>();
            std::string req_text = serialize_worker_request(
                target, hw, options, collect_profile_counters, isolated_subgraph_id,
                candidates[base + w], ext_params);
            std::ostringstream extra;
            extra.imbue(std::locale::classic());
            extra << std::setprecision(17) << "worker_deadline_sec=" << soft_deadline << "\n";
            req_text += extra.str();
            if (try_write_text_file(slot->req_file.path, req_text)) {
                slot->proc.start(worker_bin, hlpipe_path,
                                 slot->req_file.path, slot->res_file.path,
                                 slot->compiled_file.path, slot->go_file.path,
                                 options.memory_limit_bytes);
            } else {
                slot->proc.spawn_failed = true;
                slot->proc.exited = true;
                slot->proc.spawn_error = "Failed to write wave worker request file";
            }
            slots.push_back(std::move(slot));
        }

        // Phase A: Wait until all workers in the wave finish `compile_jit` (or exit/timeout).
        // Do NOT cut off the wave while `ready_count == 0` unless the full `compile_cap` expires;
        // once >= 1 worker reaches `"READY"`, start a 2.0s straggler grace window so a single
        // pathological candidate never starves already-compiled workers.
        const double compile_cap = (std::max)(1.0, (std::min)(wave_rem - 0.6,
                                                              (std::max)(stune.worker_per_cand_min_sec, stune.worker_per_cand_max_sec)));
        BudgetTimer compile_timer(compile_cap);
        std::optional<BudgetTimer> straggler_timer;
        while (!compile_timer.expired(0.0)) {
            bool all_ready_or_done = true;
            int ready_count = 0;
            for (auto &slot : slots) {
                const bool is_ready = has_signal_token(slot->compiled_file.path, "READY");
                if (is_ready) {
                    ++ready_count;
                }
                if (!slot->proc.poll_exited() && !is_ready) {
                    all_ready_or_done = false;
                }
            }
            if (all_ready_or_done) {
                break;
            }
            if (ready_count >= 1) {
                if (!straggler_timer.has_value()) {
                    straggler_timer.emplace((std::min)(2.0, compile_timer.remaining_sec()));
                } else if (straggler_timer->expired(0.0)) {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }

        // Terminate any worker still stuck in LLVM compilation so timing runs on a 100% quiet machine.
        for (auto &slot : slots) {
            if (!slot->proc.poll_exited() &&
                !has_signal_token(slot->compiled_file.path, "READY")) {
                slot->proc.terminate();
                slot->timed_out_compile = true;
            }
        }

        // Phase B: Release compiled workers strictly one by one for sequential warmup + timing.
        for (size_t w = 0; w < wave_len; ++w) {
            const size_t g_idx = base + w;
            WaveSlot &slot = *slots[w];
            if (slot.timed_out_compile) {
                (*results_out)[g_idx].timed_out = true;
                (*results_out)[g_idx].error_message = "Worker timed out during parallel compilation";
                completed[g_idx] = true;
                continue;
            }
            if (!slot.proc.poll_exited()) {
                if (batch_timer.expired(0.25)) {
                    slot.proc.terminate();
                    continue;
                }
                try_write_text_file(slot.go_file.path, "GO\n");
                const double exec_timeout = (std::min)((std::max)(1.0, batch_timer.remaining_sec() + 0.5),
                                                       (std::max)(stune.worker_per_cand_min_sec, stune.worker_per_cand_max_sec));
                if (!slot.proc.wait_with_timeout(exec_timeout)) {
                    (*results_out)[g_idx].timed_out = true;
                    (*results_out)[g_idx].error_message = "Worker timed out during sequential execution";
                    completed[g_idx] = true;
                    continue;
                }
            }

            std::string res_text;
            if (try_read_text_file(slot.res_file.path, &res_text) && !trim_ws(res_text).empty()) {
                (*results_out)[g_idx] = CandidateRunResult::deserialize_text(res_text);
            } else {
                (*results_out)[g_idx] = slot.proc.crash_result(options.memory_limit_bytes);
            }
            completed[g_idx] = true;
        }

        base += wave_len;
    }

    for (size_t j = 0; j < results_out->size(); ++j) {
        if (!completed[j] && (*results_out)[j].error_message.empty()) {
            (*results_out)[j].succeeded = false;
            (*results_out)[j].timed_out = true;
            (*results_out)[j].error_message = "Batch budget expired";
        }
    }
}
void parse_func_metric_field(const std::string &key,
                             const std::string &val,
                             FuncProfileMetrics *func) {
    if (key == "func.func_name") {
        func->func_name = unescape_line(val);
    } else if (key == "func.time_ns") {
        func->time_ns = parse_double_val(val);
    } else if (key == "func.memory_peak") {
        func->memory_peak = parse_u64_val(val);
    } else if (key == "func.stack_peak") {
        func->stack_peak = parse_u64_val(val);
    } else if (key == "func.memory_total") {
        func->memory_total = parse_u64_val(val);
    } else if (key == "func.num_allocs") {
        func->num_allocs = parse_u64_val(val);
    } else if (key == "func.avg_active_threads") {
        func->avg_active_threads = parse_double_val(val, 1.0);
    } else if (key == "func.parallel_loops") {
        func->parallel_loops = parse_u64_val(val);
    } else if (key == "func.parallel_tasks") {
        func->parallel_tasks = parse_u64_val(val);
    } else if (key == "func.points_required_at_root") {
        func->points_required_at_root = parse_u64_val(val);
    } else if (key == "func.points_computed") {
        func->points_computed = parse_u64_val(val);
    } else if (key == "func.scalar_loads") {
        func->scalar_loads = parse_u64_val(val);
    } else if (key == "func.vector_loads") {
        func->vector_loads = parse_u64_val(val);
    } else if (key == "func.gathers") {
        func->gathers = parse_u64_val(val);
    } else if (key == "func.bytes_loaded") {
        func->bytes_loaded = parse_u64_val(val);
    } else if (key == "func.scalar_stores") {
        func->scalar_stores = parse_u64_val(val);
    } else if (key == "func.vector_stores") {
        func->vector_stores = parse_u64_val(val);
    } else if (key == "func.scatters") {
        func->scatters = parse_u64_val(val);
    } else if (key == "func.bytes_stored") {
        func->bytes_stored = parse_u64_val(val);
    } else if (key == "func.realizations") {
        func->realizations = parse_u64_val(val);
    } else if (key == "func.productions") {
        func->productions = parse_u64_val(val);
    } else if (key == "func.points_required_at_realization") {
        func->points_required_at_realization = parse_u64_val(val);
    } else if (key == "func.points_required_at_production") {
        func->points_required_at_production = parse_u64_val(val);
    } else if (key == "func.points_required_inwards") {
        func->points_required_inwards = parse_u64_val(val);
    } else if (key == "func.productions_if_inwards") {
        func->productions_if_inwards = parse_u64_val(val);
    } else if (key == "func.device_copy_time_ns") {
        func->device_copy_time_ns = parse_double_val(val);
    } else if (key == "func.device_copy_bytes") {
        func->device_copy_bytes = parse_u64_val(val);
    }
}

// Parses one top-level `<key>=<val>` line from `pgas_candidate_result_v1` into `*res`.
void parse_top_level_result_field(const std::string &key,
                                  const std::string &val,
                                  CandidateRunResult *res) {
    if (key == "succeeded") {
        res->succeeded = parse_bool_val(val);
    } else if (key == "timed_out") {
        res->timed_out = parse_bool_val(val);
    } else if (key == "out_of_memory") {
        res->out_of_memory = parse_bool_val(val);
    } else if (key == "error_message") {
        res->error_message = unescape_line(val);
    } else if (key == "wall_time_ns") {
        res->wall_time_ns = parse_double_val(val);
    } else if (key == "profiled_total_ns") {
        res->profiled_total_ns = parse_double_val(val);
    } else if (key == "total_samples") {
        res->total_samples = parse_u64_val(val);
    } else if (key == "memory_peak_bytes") {
        res->memory_peak_bytes = parse_u64_val(val);
    }
}

// Holds all RAII parameter guards, cloned/isolated pipeline state, JIT context, and allocated IO buffers for one candidate run.
struct PreparedCandidateExecution {
    ScopedParameterBindings pipeline_param_guard;
    std::vector<ImageParam> boundary_params;
    Pipeline active_pipe;
    DAGInfo isolated_dag;
    ScheduleTree isolated_tree;
    ScopedParameterBindings isolated_param_guard;
    Target run_target;
    RunnerJITUserContext ctx;
    PreparedPipelineIO io;
};

// Populates failure/OOM fields on `*result` from `ctx` and returns false.
bool finalize_runner_failure(RunnerJITUserContext &ctx, CandidateRunResult *result) {
    result->succeeded = false;
    result->out_of_memory = ctx.out_of_memory.load(std::memory_order_relaxed);
    result->memory_peak_bytes =
        (std::max)(result->memory_peak_bytes, ctx.peak_bytes.load(std::memory_order_relaxed));
    result->error_message = ctx.get_error_string();
    if (result->error_message.empty()) {
        result->error_message = result->out_of_memory ?
                                    "Candidate exceeded memory_limit_bytes" :
                                    "Candidate runtime error";
    }
    return false;
}

// Clones or isolates `pipeline`, applies `candidate`, binds IO buffers, and JIT-compiles into `*exec_out`; returns false on bounds/OOM error.
bool prepare_candidate_execution_pipeline(const Pipeline &pipeline,
                                          const ScheduleTree &candidate,
                                          const DAGInfo &dag,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          const PGASOptions &options,
                                          bool collect_profile_counters,
                                          int isolated_subgraph_id,
                                          bool reuse_bound_inputs,
                                          PreparedCandidateExecution *exec_out,
                                          CandidateRunResult *result_out) {
    if (!reuse_bound_inputs) {
        exec_out->pipeline_param_guard = ScopedParameterBindings(pipeline);
    }

    Target base_target = target.has_unknowns() ? get_host_target() : target;
    base_target = base_target
                      .without_feature(Target::NoRuntime)
                      .without_feature(Target::NoBoundsQuery)
                      .without_feature(Target::Profile)
                      .without_feature(Target::ProfileByTimer)
                      .without_feature(Target::TraceLoads)
                      .without_feature(Target::TraceStores)
                      .without_feature(Target::TraceRealizations)
                      .without_feature(Target::TracePipeline)
                      .without_feature(Target::TraceBoundsRequired);

    Pipeline cloned = clone_unscheduled_pipeline(pipeline);
    Pipeline isolated_pipe;
    const bool use_isolated = try_build_isolated_subpipeline(
        cloned, dag, candidate, isolated_subgraph_id, base_target, hw, options.tuning,
        &isolated_pipe, &exec_out->isolated_dag, &exec_out->isolated_tree, &exec_out->boundary_params);
    if (!use_isolated && isolated_subgraph_id >= 0) {
        // Re-clone cleanly in case `try_build_isolated_subpipeline` partially substituted `cloned`.
        cloned = clone_unscheduled_pipeline(pipeline);
    }

    exec_out->active_pipe = use_isolated ? std::move(isolated_pipe) : std::move(cloned);
    const DAGInfo &active_dag = use_isolated ? exec_out->isolated_dag : dag;
    const ScheduleTree &active_tree = use_isolated ? exec_out->isolated_tree : candidate;

    if (use_isolated) {
        exec_out->isolated_param_guard = ScopedParameterBindings(exec_out->active_pipe);
    }

    exec_out->run_target = collect_profile_counters ?
                               base_target.with_feature(Target::Profile) :
                               base_target;
    if (base_target.has_gpu_feature() || active_dag.nodes.size() >= 10) {
        // Strip `.specialize()` branches during intermediate JIT tournament screening on GPU
        // (`2x` `ptxas` savings) and >=10-node CPU pipelines; full specialization emits in final AOT.
        ScheduleTree lean_tree = active_tree;
        for (FuncScheduleSpec &lfs : lean_tree.funcs) {
            lfs.specializations.clear();
            lfs.param_guards.clear();
        }
        lean_tree.apply_to_pipeline(exec_out->active_pipe, exec_out->run_target);
    } else {
        active_tree.apply_to_pipeline(exec_out->active_pipe, exec_out->run_target);
    }
    configure_runner_handlers(exec_out->active_pipe, exec_out->ctx, options.memory_limit_bytes);

    exec_out->io = prepare_pipeline_io(
        exec_out->active_pipe, active_dag, base_target, options, /*use_proxy_scale=*/false);

    if (exec_out->ctx.had_error.load(std::memory_order_acquire) ||
        exec_out->ctx.out_of_memory.load(std::memory_order_relaxed)) {
        result_out->succeeded = false;
        result_out->out_of_memory = exec_out->ctx.out_of_memory.load(std::memory_order_relaxed);
        result_out->error_message = exec_out->ctx.get_error_string();
        if (result_out->error_message.empty() && result_out->out_of_memory) {
            result_out->error_message = "Candidate exceeded memory limit during input bounds inference";
        }
        return false;
    }

    exec_out->active_pipe.compile_jit(exec_out->run_target);
    return true;
}

// Runs `max(1, num_warmups)` realizations outside `ProfilerScope` and records the last call's duration in `*single_call_sec_out`.
bool run_warmup_calibration(PreparedCandidateExecution &exec,
                            Realization &output_realization,
                            int num_warmups,
                            double *single_call_sec_out) {
    const int pre_calls = (std::max)(1, num_warmups);
    double t1_sec = 0.0;
    for (int w = 0; w < pre_calls; ++w) {
        const auto w0 = std::chrono::steady_clock::now();
        exec.active_pipe.realize(&exec.ctx, output_realization, exec.run_target);
        if (exec.ctx.had_error.load(std::memory_order_acquire) ||
            exec.ctx.out_of_memory.load(std::memory_order_relaxed) ||
            !sync_output_buffers(exec.io.output_buffers, exec.ctx)) {
            return false;
        }
        const auto w1 = std::chrono::steady_clock::now();
        t1_sec = std::chrono::duration<double>(w1 - w0).count();
    }
    *single_call_sec_out = t1_sec;
    return true;
}

// Computes the per-epoch iteration count needed to span `target_epoch_sec`, clamped to `[1, max_iters]`.
int compute_calibrated_inner_iters(double single_call_sec, double target_epoch_sec, int max_iters) {
    if (single_call_sec >= target_epoch_sec) {
        return 1;
    }
    const double raw = std::ceil(target_epoch_sec / (std::max)(single_call_sec, 1e-6));
    return static_cast<int>(std::clamp(raw, 1.0, static_cast<double>(max_iters)));
}

// Executes `num_epochs` of `inner_iters` realizations with device sync, writing the minimum per-call time (ns) into `*min_wall_ns_out`.
bool run_timed_epoch_loop(PreparedCandidateExecution &exec,
                          CacheScrubber &scrubber,
                          Realization &output_realization,
                          int num_epochs,
                          int inner_iters,
                          bool scrub_every_epoch,
                          double *min_wall_ns_out) {
    double min_wall_ns = (std::numeric_limits<double>::infinity)();
    for (int epoch = 0; epoch < num_epochs; ++epoch) {
        if (scrub_every_epoch || (inner_iters == 1 && epoch > 0)) {
            scrubber.scrub();
        }
        const auto t0 = std::chrono::steady_clock::now();
        for (int it = 0; it < inner_iters; ++it) {
            exec.active_pipe.realize(&exec.ctx, output_realization, exec.run_target);
            if (exec.ctx.had_error.load(std::memory_order_acquire) ||
                exec.ctx.out_of_memory.load(std::memory_order_relaxed)) {
                return false;
            }
        }
        if (!sync_output_buffers(exec.io.output_buffers, exec.ctx)) {
            return false;
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double epoch_ns =
            std::chrono::duration<double, std::nano>(t1 - t0).count() /
            static_cast<double>(inner_iters);
        min_wall_ns = (std::min)(min_wall_ns, epoch_ns);
    }
    *min_wall_ns_out = min_wall_ns;
    return true;
}

// Runs warmup calibration and timed epochs (inside `ProfilerScope` when `collect_profile_counters` is true), populating `*result_out`.
bool execute_calibrated_timing_epochs(PreparedCandidateExecution &exec,
                                      const HardwareProfile &hw,
                                      const PGASOptions &options,
                                      bool collect_profile_counters,
                                      CandidateRunResult *result_out) {
    Realization output_realization(exec.io.output_buffers);
    CacheScrubber scrubber(hw, options.tuning.search.llc_scrub_multiplier);

    const int num_epochs = (std::max)(1, options.profile_runs);
    const int num_warmups = (std::max)(0, options.warmup_runs);

    if (!collect_profile_counters) {
        double t1_sec = 0.0;
        if (!run_warmup_calibration(exec, output_realization, num_warmups, &t1_sec)) {
            return finalize_runner_failure(exec.ctx, result_out);
        }

        const double per_epoch_wall_sec = (std::max)(0.004, 0.015 / static_cast<double>(num_epochs));
        const int inner_iters = compute_calibrated_inner_iters(t1_sec, per_epoch_wall_sec, 100);

        double min_wall_ns = (std::numeric_limits<double>::infinity)();
        if (!run_timed_epoch_loop(exec, scrubber, output_realization, num_epochs, inner_iters,
                                  /*scrub_every_epoch=*/true, &min_wall_ns)) {
            return finalize_runner_failure(exec.ctx, result_out);
        }
        if (exec.run_target.has_gpu_feature() && min_wall_ns < 1000.0) {
            result_out->error_message = "Degenerate zero-launch GPU schedule";
            return false;
        }

        result_out->wall_time_ns = std::isfinite(min_wall_ns) ? min_wall_ns : 0.0;
        result_out->memory_peak_bytes = exec.ctx.peak_bytes.load(std::memory_order_relaxed);
        result_out->succeeded = true;
        return true;
    }

    using GetStateFn = halide_profiler_state *(*)();
    using LockFn = void (*)(halide_profiler_state *);
    using ResetFn = void (*)();

    auto get_state = reinterpret_cast<GetStateFn>(
        JITSharedRuntime::find_symbol(exec.run_target, "halide_profiler_get_state"));
    auto lock_state = reinterpret_cast<LockFn>(
        JITSharedRuntime::find_symbol(exec.run_target, "halide_profiler_lock"));
    auto unlock_state = reinterpret_cast<LockFn>(
        JITSharedRuntime::find_symbol(exec.run_target, "halide_profiler_unlock"));
    auto reset_profiler = reinterpret_cast<ResetFn>(
        JITSharedRuntime::find_symbol(exec.run_target, "halide_profiler_reset"));

    const int sleep_us = (std::max)(10, options.tuning.search.profiler_sleep_us);
    halide_profiler_state *prof_state = get_state ? get_state() : nullptr;
    ScopedProfilerSleepTime sleep_guard(prof_state, lock_state, unlock_state, sleep_us);

    double t1_sec = 0.0;
    const bool warmup_ok = run_warmup_calibration(exec, output_realization, num_warmups, &t1_sec);
    if (prof_state && prof_state->instances != nullptr) {
        if (lock_state && unlock_state) {
            lock_state(prof_state);
            prof_state->instances = nullptr;
            unlock_state(prof_state);
        } else {
            prof_state->instances = nullptr;
        }
    }
    if (!warmup_ok) {
        return finalize_runner_failure(exec.ctx, result_out);
    }

    const double per_epoch_prof_sec = (std::max)(0.006, 0.030 / static_cast<double>(num_epochs));
    const int inner_iters = compute_calibrated_inner_iters(t1_sec, per_epoch_prof_sec, 150);

    if (reset_profiler) {
        reset_profiler();
    }
    sleep_guard.enforce(sleep_us);
    scrubber.scrub();

    double min_wall_ns = (std::numeric_limits<double>::infinity)();
    bool epochs_ok = false;
    {
        ProfilerScope scope(exec.active_pipe);
        epochs_ok = run_timed_epoch_loop(exec, scrubber, output_realization, num_epochs, inner_iters,
                                         /*scrub_every_epoch=*/false, &min_wall_ns);
        if (epochs_ok) {
            populate_profiler_stage_metrics(scope.pipeline_stats(), result_out);
        }
    }
    if (!epochs_ok) {
        return finalize_runner_failure(exec.ctx, result_out);
    }

    result_out->memory_peak_bytes =
        (std::max)(result_out->memory_peak_bytes, exec.ctx.peak_bytes.load(std::memory_order_relaxed));
    result_out->wall_time_ns = std::isfinite(min_wall_ns) ? min_wall_ns : result_out->profiled_total_ns;
    if (result_out->profiled_total_ns <= 0.0) {
        result_out->profiled_total_ns = result_out->wall_time_ns;
    }
    result_out->succeeded = true;
    return true;
}

// Evaluates `candidates[start_idx..]` sequentially in process, re-inferring shared input bounds if any candidate halo overflows.
void evaluate_batch_in_process(const Pipeline &pipeline,
                               const std::vector<ScheduleTree> &candidates,
                               size_t start_idx,
                               const DAGInfo &dag,
                               const Target &target,
                               const HardwareProfile &hw,
                               const PGASOptions &options,
                               bool collect_profile_counters,
                               int isolated_subgraph_id,
                               BudgetTimer &batch_timer,
                               std::vector<CandidateRunResult> *results) {
    ScopedParameterBindings shared_guard(pipeline);
    const bool share_full_inputs = (isolated_subgraph_id < 0);

    for (size_t i = start_idx; i < candidates.size(); ++i) {
        if (batch_timer.expired(0.15)) {
            (*results)[i].succeeded = false;
            (*results)[i].timed_out = true;
            (*results)[i].error_message = "Batch budget expired";
            continue;
        }
        (*results)[i] = evaluate_candidate_in_process(
            pipeline, candidates[i], dag, target, hw, options,
            collect_profile_counters, isolated_subgraph_id,
            /*reuse_bound_inputs=*/share_full_inputs);
        if (!(*results)[i].succeeded && share_full_inputs &&
            (contains_case_insensitive((*results)[i].error_message, "before the min") ||
             contains_case_insensitive((*results)[i].error_message, "beyond the min") ||
             contains_case_insensitive((*results)[i].error_message, "beyond the max"))) {
            shared_guard.restore();
            shared_guard = ScopedParameterBindings(pipeline);
            (*results)[i] = evaluate_candidate_in_process(
                pipeline, candidates[i], dag, target, hw, options,
                collect_profile_counters, isolated_subgraph_id,
                /*reuse_bound_inputs=*/true);
        }
    }
}

// Evaluates `candidates` sequentially through `options.exec_hook` under `batch_timer`.
void evaluate_batch_via_remote_hook(const Pipeline &pipeline,
                                    const std::vector<ScheduleTree> &candidates,
                                    const DAGInfo &dag,
                                    const Target &target,
                                    const HardwareProfile &hw,
                                    const PGASOptions &options,
                                    bool collect_profile_counters,
                                    BudgetTimer &batch_timer,
                                    std::vector<CandidateRunResult> *results) {
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (batch_timer.expired(0.2)) {
            (*results)[i].timed_out = true;
            (*results)[i].error_message = "Batch budget expired";
            continue;
        }
        (*results)[i] = evaluate_candidate_via_remote_hook(
            pipeline, candidates[i], dag, target, hw, options,
            collect_profile_counters, batch_timer.remaining_sec());
    }
}

// Marks any uncompleted entries in `(*results)[from_idx..]` with `"Batch budget expired"`.
void mark_remaining_batch_timed_out(size_t from_idx,
                                    const std::vector<bool> &completed,
                                    std::vector<CandidateRunResult> *results) {
    for (size_t j = from_idx; j < results->size(); ++j) {
        if (!completed[j] && (*results)[j].error_message.empty()) {
            (*results)[j].succeeded = false;
            (*results)[j].timed_out = true;
            (*results)[j].error_message = "Batch budget expired";
        }
    }
}

}  // namespace

// -----------------------------------------------------------------------------
// CandidateRunResult serialization & deserialization
// -----------------------------------------------------------------------------

std::string CandidateRunResult::serialize_text() const {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(17);

    oss << "pgas_candidate_result_v1\n";
    oss << "succeeded=" << (succeeded ? 1 : 0) << "\n";
    oss << "timed_out=" << (timed_out ? 1 : 0) << "\n";
    oss << "out_of_memory=" << (out_of_memory ? 1 : 0) << "\n";
    oss << "error_message=" << escape_line(error_message) << "\n";
    oss << "wall_time_ns=" << wall_time_ns << "\n";
    oss << "profiled_total_ns=" << profiled_total_ns << "\n";
    oss << "total_samples=" << total_samples << "\n";
    oss << "memory_peak_bytes=" << memory_peak_bytes << "\n";
    oss << "num_funcs=" << func_metrics.size() << "\n";

    for (const auto &[key, m] : func_metrics) {
        const std::string &fname = m.func_name.empty() ? key : m.func_name;
        oss << "func.begin=" << escape_line(key) << "\n";
        oss << "func.func_name=" << escape_line(fname) << "\n";
        oss << "func.time_ns=" << m.time_ns << "\n";
        oss << "func.memory_peak=" << m.memory_peak << "\n";
        oss << "func.stack_peak=" << m.stack_peak << "\n";
        oss << "func.memory_total=" << m.memory_total << "\n";
        oss << "func.num_allocs=" << m.num_allocs << "\n";
        oss << "func.avg_active_threads=" << m.avg_active_threads << "\n";
        oss << "func.parallel_loops=" << m.parallel_loops << "\n";
        oss << "func.parallel_tasks=" << m.parallel_tasks << "\n";
        oss << "func.points_required_at_root=" << m.points_required_at_root << "\n";
        oss << "func.points_computed=" << m.points_computed << "\n";
        oss << "func.scalar_loads=" << m.scalar_loads << "\n";
        oss << "func.vector_loads=" << m.vector_loads << "\n";
        oss << "func.gathers=" << m.gathers << "\n";
        oss << "func.bytes_loaded=" << m.bytes_loaded << "\n";
        oss << "func.scalar_stores=" << m.scalar_stores << "\n";
        oss << "func.vector_stores=" << m.vector_stores << "\n";
        oss << "func.scatters=" << m.scatters << "\n";
        oss << "func.bytes_stored=" << m.bytes_stored << "\n";
        oss << "func.realizations=" << m.realizations << "\n";
        oss << "func.productions=" << m.productions << "\n";
        oss << "func.points_required_at_realization=" << m.points_required_at_realization << "\n";
        oss << "func.points_required_at_production=" << m.points_required_at_production << "\n";
        oss << "func.points_required_inwards=" << m.points_required_inwards << "\n";
        oss << "func.productions_if_inwards=" << m.productions_if_inwards << "\n";
        oss << "func.device_copy_time_ns=" << m.device_copy_time_ns << "\n";
        oss << "func.device_copy_bytes=" << m.device_copy_bytes << "\n";
        oss << "func.end\n";
    }

    return oss.str();
}

CandidateRunResult CandidateRunResult::deserialize_text(const std::string &text) {
    const std::string trimmed = trim_ws(text);
    if (!trimmed.empty() && trimmed.front() == '{') {
        return parse_minimal_json_result(trimmed);
    }

    CandidateRunResult res;
    std::istringstream iss(text);
    std::string line;

    bool in_func = false;
    std::string cur_key;
    FuncProfileMetrics cur_func;

    auto commit_func = [&]() {
        if (in_func && !cur_key.empty()) {
            if (cur_func.func_name.empty()) {
                cur_func.func_name = cur_key;
            }
            res.func_metrics[cur_key] = std::move(cur_func);
        }
        in_func = false;
        cur_key.clear();
        cur_func = FuncProfileMetrics{};
    };

    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#' || line == "pgas_candidate_result_v1") {
            continue;
        }
        if (line == "func.end") {
            commit_func();
            continue;
        }

        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);

        if (key == "func.begin") {
            commit_func();
            in_func = true;
            cur_key = unescape_line(val);
            cur_func = FuncProfileMetrics{};
            cur_func.func_name = cur_key;
        } else if (in_func) {
            parse_func_metric_field(key, val, &cur_func);
        } else {
            parse_top_level_result_field(key, val, &res);
        }
    }

    commit_func();
    return res;
}

// -----------------------------------------------------------------------------
// In-process candidate evaluation
// -----------------------------------------------------------------------------

CandidateRunResult evaluate_candidate_in_process(
    const Pipeline &pipeline,
    const ScheduleTree &candidate,
    const DAGInfo &dag,
    const Target &target,
    const HardwareProfile &hw,
    const PGASOptions &options,
    bool collect_profile_counters,
    int isolated_subgraph_id,
    bool reuse_bound_inputs,
    const std::function<bool()> &on_compiled_wait_for_go) {
    CandidateRunResult result;
    if (!pipeline.defined()) {
        result.error_message = "Pipeline is undefined";
        return result;
    }

    std::string jit_reason;
    if (!can_host_jit_execute(target, &jit_reason)) {
        result.error_message = std::move(jit_reason);
        return result;
    }

    try {
        ScopedHighResTimer timer_guard;
        PreparedCandidateExecution exec;
        // Declared after `exec` so `halide_profiler_reset()` always runs *before* `~exec` unmaps
        // the candidate's `JITModule` string constants (including on warmup/bounds error paths).
        struct ScopedProfilerCleanup {
            Target run_target;
            bool active = false;
            ~ScopedProfilerCleanup() {
                if (!active) {
                    return;
                }
                using GetStateFn = halide_profiler_state *(*)();
                if (auto gs = reinterpret_cast<GetStateFn>(
                        JITSharedRuntime::find_symbol(run_target, "halide_profiler_get_state"))) {
                    if (halide_profiler_state *st = gs()) {
                        st->instances = nullptr;
                    }
                }
                using ResetFn = void (*)();
                if (auto fn = reinterpret_cast<ResetFn>(
                        JITSharedRuntime::find_symbol(run_target, "halide_profiler_reset"))) {
                    fn();
                }
            }
        } profiler_cleanup;

        if (!prepare_candidate_execution_pipeline(
                pipeline, candidate, dag, target, hw, options,
                collect_profile_counters, isolated_subgraph_id, reuse_bound_inputs,
                &exec, &result)) {
            return result;
        }
        if (on_compiled_wait_for_go && !on_compiled_wait_for_go()) {
            result.timed_out = true;
            result.error_message = "Batch budget expired";
            return result;
        }
        profiler_cleanup.run_target = exec.run_target;
        profiler_cleanup.active = collect_profile_counters;

        execute_calibrated_timing_epochs(exec, hw, options, collect_profile_counters, &result);
        return result;
    } catch (const Halide::Error &e) {
        result.succeeded = false;
        result.error_message = e.what();
        result.out_of_memory = is_oom_error_text(result.error_message);
        return result;
    } catch (const std::bad_alloc &) {
        result.succeeded = false;
        result.out_of_memory = true;
        result.error_message = "std::bad_alloc during candidate evaluation";
        return result;
    } catch (const std::exception &e) {
        result.succeeded = false;
        result.error_message = e.what();
        result.out_of_memory = is_oom_error_text(result.error_message);
        return result;
    }
}

// -----------------------------------------------------------------------------
// Top-level candidate evaluation dispatchers (RemoteHook / Worker / InProcess)
// -----------------------------------------------------------------------------

CandidateRunResult evaluate_candidate(const Pipeline &pipeline,
                                      const ScheduleTree &candidate,
                                      const DAGInfo &dag,
                                      const Target &target,
                                      const HardwareProfile &hw,
                                      const PGASOptions &options,
                                      bool collect_profile_counters,
                                      double timeout_sec,
                                      int isolated_subgraph_id) {
    if (!options.exec_hook.empty()) {
        return evaluate_candidate_via_remote_hook(
            pipeline, candidate, dag, target, hw, options, collect_profile_counters, timeout_sec);
    }

    if (options.sandbox_mode == SandboxMode::InProcess) {
        return evaluate_candidate_in_process(
            pipeline, candidate, dag, target, hw, options, collect_profile_counters, isolated_subgraph_id);
    }

    std::string jit_reason;
    if (!can_host_jit_execute(target, &jit_reason)) {
        CandidateRunResult unsupported;
        unsupported.error_message = std::move(jit_reason);
        return unsupported;
    }

    static std::atomic<bool> serialization_supported{true};
    static std::once_flag fallback_log_once;

    if (!serialization_supported.load(std::memory_order_relaxed)) {
        return evaluate_candidate_in_process(
            pipeline, candidate, dag, target, hw, options, collect_profile_counters, isolated_subgraph_id);
    }

    const std::string worker_bin = locate_worker_executable(options);
    if (worker_bin.empty()) {
        std::call_once(fallback_log_once, []() {
            aslog(1) << "ProfileGuided: halide_pgas_worker binary not found; "
                     << "falling back to in-process ProfilerScope runner.\n";
        });
        return evaluate_candidate_in_process(
            pipeline, candidate, dag, target, hw, options, collect_profile_counters, isolated_subgraph_id);
    }

    try {
        ScopedTempFile hlpipe_file("pgas_pipe_", ".hlpipe");
        ScopedTempFile req_file("pgas_req_", ".txt");
        ScopedTempFile res_file("pgas_res_", ".txt");

        std::map<std::string, Parameter> ext_params;
        Halide::serialize_pipeline(pipeline, hlpipe_file.path, ext_params);

        const std::string req_text = serialize_worker_request(
            target, hw, options, collect_profile_counters,
            isolated_subgraph_id, candidate, ext_params);
        if (!try_write_text_file(req_file.path, req_text)) {
            CandidateRunResult io_err;
            io_err.error_message = "Failed to write worker request file: " + req_file.path;
            return io_err;
        }

        return spawn_worker_process(
            worker_bin, hlpipe_file.path, req_file.path, res_file.path,
            options.memory_limit_bytes, timeout_sec);
    } catch (const Halide::Error &e) {
        const std::string msg(e.what());
        if (contains_case_insensitive(msg, "Serialization is not supported")) {
            serialization_supported.store(false, std::memory_order_relaxed);
        }
        std::call_once(fallback_log_once, [&msg]() {
            aslog(1) << "ProfileGuided: pipeline serialization unavailable (" << msg
                     << "); falling back to in-process ProfilerScope runner.\n";
        });
    } catch (const std::exception &e) {
        const std::string msg(e.what());
        std::call_once(fallback_log_once, [&msg]() {
            aslog(1) << "ProfileGuided: worker setup failed (" << msg
                     << "); falling back to in-process ProfilerScope runner.\n";
        });
    }

    return evaluate_candidate_in_process(
        pipeline, candidate, dag, target, hw, options, collect_profile_counters, isolated_subgraph_id);
}

std::vector<CandidateRunResult> evaluate_candidates_batch(
    const Pipeline &pipeline,
    const std::vector<ScheduleTree> &candidates,
    const DAGInfo &dag,
    const Target &target,
    const HardwareProfile &hw,
    const PGASOptions &options,
    bool collect_profile_counters,
    double total_timeout_sec,
    int isolated_subgraph_id) {
    std::vector<CandidateRunResult> results(candidates.size());
    if (candidates.empty()) {
        return results;
    }

    BudgetTimer batch_timer((std::max)(0.5, total_timeout_sec));

    if (!options.exec_hook.empty()) {
        evaluate_batch_via_remote_hook(
            pipeline, candidates, dag, target, hw, options,
            collect_profile_counters, batch_timer, &results);
        return results;
    }

    if (options.sandbox_mode == SandboxMode::InProcess) {
        evaluate_batch_in_process(
            pipeline, candidates, 0, dag, target, hw, options,
            collect_profile_counters, isolated_subgraph_id, batch_timer, &results);
        return results;
    }

    std::string jit_reason;
    if (!can_host_jit_execute(target, &jit_reason)) {
        for (auto &r : results) {
            r.error_message = jit_reason;
        }
        return results;
    }

    const std::string worker_bin = locate_worker_executable(options);
    if (worker_bin.empty()) {
        evaluate_batch_in_process(
            pipeline, candidates, 0, dag, target, hw, options,
            collect_profile_counters, isolated_subgraph_id, batch_timer, &results);
        return results;
    }

    try {
        Pipeline iso_pipe;
        DAGInfo iso_dag;
        std::vector<ImageParam> iso_boundary_params;
        std::map<std::string, std::string> iso_stand_in_to_orig;
        std::vector<ScheduleTree> iso_candidates;
        int eff_iso_id = isolated_subgraph_id;

        if (isolated_subgraph_id >= 0 && options.tuning.search.enable_isolated_subgraph_eval) {
            Target clean_tgt = (target.has_unknowns() ? get_host_target() : target)
                                   .without_feature(Target::NoRuntime)
                                   .without_feature(Target::Profile);
            Pipeline cloned_src = clone_unscheduled_pipeline(pipeline);
            ScheduleTree dummy_sub_tree;
            if (try_build_isolated_subpipeline(
                    cloned_src, dag, candidates[0], isolated_subgraph_id, clean_tgt, hw, options.tuning,
                    &iso_pipe, &iso_dag, &dummy_sub_tree, &iso_boundary_params, &iso_stand_in_to_orig)) {
                iso_candidates.reserve(candidates.size());
                bool all_remapped = true;
                for (const ScheduleTree &c_tree : candidates) {
                    ScheduleTree mapped;
                    if (!remap_candidate_to_isolated_subdag(iso_dag, iso_stand_in_to_orig, c_tree, &mapped)) {
                        all_remapped = false;
                        break;
                    }
                    iso_candidates.push_back(std::move(mapped));
                }
                if (all_remapped) {
                    eff_iso_id = -1;
                } else {
                    iso_candidates.clear();
                }
            }
        }

        const Pipeline &serial_pipe = iso_candidates.empty() ? pipeline : iso_pipe;
        const std::vector<ScheduleTree> &active_cands = iso_candidates.empty() ? candidates : iso_candidates;

        ScopedTempFile hlpipe_file("pgas_bpipe_", ".hlpipe");
        std::map<std::string, Parameter> ext_params;
        Halide::serialize_pipeline(serial_pipe, hlpipe_file.path, ext_params);

        const int phys_cores = hw.core_topology.performance_cores > 0 ?
                                   hw.core_topology.performance_cores :
                                   4;
        int max_workers = std::clamp(
            options.tuning.search.parallel_compile_workers, 1, (std::max)(1, phys_cores / 2));
        if (target.has_gpu_feature()) {
            // Use persistent single-context batch worker on GPU to avoid WDDM/CUDA per-process
            // `cuInit` + `cuCtxCreate` serialization overhead and duplicate `infer_input_bounds` compiles.
            max_workers = 1;
        }
#ifdef _WIN32
        // On Windows, persistent batch evaluation (`run_worker_batch_evaluation`) avoids repeated
        // `CreateProcessA` + 150 MB `Halide.dll` load + duplicate IO allocation while still isolating
        // crashes/watchdog timeouts per candidate (`start_idx = next_uncompleted + 1`).
        max_workers = 1;
#else
        if (eff_iso_id < 0 && dag.nodes.size() >= 32) {
            max_workers = (std::min)(max_workers, 2);
        }
#endif
        if (max_workers >= 2 && active_cands.size() >= 2) {
            evaluate_batch_parallel_waves(
                worker_bin, hlpipe_file.path, active_cands, target, hw, options,
                collect_profile_counters, eff_iso_id, max_workers, ext_params,
                batch_timer, &results);
            return results;
        }

        std::vector<bool> completed(active_cands.size(), false);
        size_t start_idx = 0;

        while (start_idx < active_cands.size() && !batch_timer.expired(1.2)) {
            ScopedTempFile req_file("pgas_breq_", ".txt");
            ScopedTempFile res_file("pgas_bres_", ".txt");

            const double rem_sec = batch_timer.remaining_sec();
            const double soft_deadline = (std::max)(0.5, rem_sec - 0.4);
            const std::string req_text = serialize_worker_batch_request(
                target, hw, options, collect_profile_counters, eff_iso_id,
                soft_deadline, active_cands, start_idx, ext_params);
            if (!try_write_text_file(req_file.path, req_text)) {
                evaluate_batch_in_process(
                    pipeline, candidates, start_idx, dag, target, hw, options,
                    collect_profile_counters, isolated_subgraph_id, batch_timer, &results);
                return results;
            }

            const CandidateRunResult proc_status = spawn_worker_process(
                worker_bin, hlpipe_file.path, req_file.path, res_file.path,
                options.memory_limit_bytes, rem_sec + 1.5);
            parse_batch_results_file(res_file.path, start_idx, active_cands.size(), results, completed);

            size_t next_uncompleted = start_idx;
            while (next_uncompleted < candidates.size() && completed[next_uncompleted]) {
                ++next_uncompleted;
            }
            if (next_uncompleted >= candidates.size()) {
                break;
            }

            // Attribute the crash/OOM/watchdog exit to the single candidate that was in flight.
            results[next_uncompleted].succeeded = false;
            results[next_uncompleted].timed_out = proc_status.timed_out;
            results[next_uncompleted].out_of_memory = proc_status.out_of_memory;
            results[next_uncompleted].error_message =
                proc_status.error_message.empty() ?
                    "Worker exited before completing candidate" :
                    proc_status.error_message;
            completed[next_uncompleted] = true;

            if (proc_status.timed_out && batch_timer.expired(1.2)) {
                mark_remaining_batch_timed_out(next_uncompleted + 1, completed, &results);
                break;
            }
            start_idx = next_uncompleted + 1;
        }

        mark_remaining_batch_timed_out(0, completed, &results);
        return results;
    } catch (...) {
        evaluate_batch_in_process(
            pipeline, candidates, 0, dag, target, hw, options,
            collect_profile_counters, isolated_subgraph_id, batch_timer, &results);
        return results;
    }
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
