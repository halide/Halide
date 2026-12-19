// Worker side of candidate evaluation: compiles one candidate (optionally as an isolated
// sub-pipeline) and times it in this process. Also linked into `halide_profile_guided_worker`.

#include "runner/Runner.h"

#include "ASLog.h"
#include "analysis/Dataflow.h"
#include "halide_benchmark.h"
#include "hardware/Model.h"
#include "runner/Bindings.h"
#include "runner/Process.h"
#include "runner/Protocol.h"
#include "util/ScalarType.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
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
#endif

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

// Extracts the raw string/scalar value of `"<key>": <val>` from a flat JSON object, or `std::nullopt` if absent.
// Only a string token followed by `:` is treated as a key, so a string value that happens to equal `key`
// is never mistaken for it.
std::optional<std::string> extract_flat_json_field(const std::string &json, const char *key) {
    size_t pos = 0;
    while (true) {
        pos = json.find('"', pos);
        if (pos == std::string::npos) {
            return std::nullopt;
        }
        const size_t token_begin = ++pos;
        while (pos < json.size() && json[pos] != '"') {
            pos += (json[pos] == '\\') ? 2 : 1;
        }
        if (pos >= json.size()) {
            return std::nullopt;
        }
        const size_t token_end = pos++;
        size_t after = pos;
        while (after < json.size() && std::isspace(static_cast<unsigned char>(json[after]))) {
            ++after;
        }
        if (after < json.size() && json[after] == ':' &&
            json.compare(token_begin, token_end - token_begin, key) == 0) {
            pos = after;
            break;
        }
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
        const std::string env_val = Halide::Internal::get_env_variable(env_override);
        if (!env_val.empty() && can_load_one(env_val.c_str())) {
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

bool is_input_bounds_error_text(const std::string &error_message) {
    return contains_case_insensitive(error_message, "before the min") ||
           contains_case_insensitive(error_message, "beyond the min") ||
           contains_case_insensitive(error_message, "beyond the max");
}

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
    uint64_t baseline_phys_footprint_bytes = 0;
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
#ifdef __APPLE__
    ctx.baseline_phys_footprint_bytes = query_phys_footprint_bytes();
#endif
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
#ifdef __APPLE__
    if (ctx.limit_bytes > 0) {
        const uint64_t cur = query_phys_footprint_bytes();
        const uint64_t delta = cur > ctx.baseline_phys_footprint_bytes ?
                                   (cur - ctx.baseline_phys_footprint_bytes) :
                                   0ULL;
        uint64_t prev_peak = ctx.peak_bytes.load(std::memory_order_relaxed);
        while (delta > prev_peak &&
               !ctx.peak_bytes.compare_exchange_weak(
                   prev_peak, delta, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
        // Allow 64 MiB of one-time Metal compiler / command-queue state above the baseline before
        // rejecting device-buffer spikes against `limit_bytes`.
        constexpr uint64_t kDeviceStateGraceBytes = 64ULL << 20;
        if (delta > ctx.limit_bytes + kDeviceStateGraceBytes) {
            ctx.out_of_memory.store(true, std::memory_order_relaxed);
            ctx.record_error("Candidate exceeded memory_limit_bytes (unified/GPU physical footprint)");
            return false;
        }
    }
#endif
    return !ctx.had_error.load(std::memory_order_acquire) &&
           !ctx.out_of_memory.load(std::memory_order_relaxed);
}

// Profiler entry points of the JIT shared runtime for one target, looked up once.
class JitProfilerRuntime {
public:
    explicit JitProfilerRuntime(const Target &target) {
        using GetStateFn = halide_profiler_state *(*)();
        auto get_state = reinterpret_cast<GetStateFn>(
            JITSharedRuntime::find_symbol(target, "halide_profiler_get_state"));
        lock_ = reinterpret_cast<LockFn>(JITSharedRuntime::find_symbol(target, "halide_profiler_lock"));
        unlock_ = reinterpret_cast<LockFn>(JITSharedRuntime::find_symbol(target, "halide_profiler_unlock"));
        reset_ = reinterpret_cast<ResetFn>(JITSharedRuntime::find_symbol(target, "halide_profiler_reset"));
        state_ = get_state ? get_state() : nullptr;
    }

    halide_profiler_state *state() const {
        return state_;
    }

    // Runs `fn(state)`, under the profiler lock when the runtime exports one.
    template<typename Fn>
    void with_lock(Fn fn) const {
        if (!state_) {
            return;
        }
        if (lock_ && unlock_) {
            lock_(state_);
            fn(*state_);
            unlock_(state_);
        } else {
            fn(*state_);
        }
    }

    // Detaches the pipeline instances registered so far, so the next report only covers later runs.
    void clear_instances() const {
        if (state_ && state_->instances != nullptr) {
            with_lock([](halide_profiler_state &st) { st.instances = nullptr; });
        }
    }

    void reset() const {
        if (reset_) {
            reset_();
        }
    }

private:
    using LockFn = void (*)(halide_profiler_state *);
    using ResetFn = void (*)();

    halide_profiler_state *state_ = nullptr;
    LockFn lock_ = nullptr;
    LockFn unlock_ = nullptr;
    ResetFn reset_ = nullptr;
};

// RAII helper setting halide_profiler_state::sleep_time and restoring it on scope exit.
class ScopedProfilerSleepTime {
    const JitProfilerRuntime &runtime_;
    int prev_sleep_us_ = 1000;

public:
    ScopedProfilerSleepTime(const JitProfilerRuntime &runtime, int sleep_us)
        : runtime_(runtime) {
        runtime_.with_lock([&](halide_profiler_state &st) {
            prev_sleep_us_ = st.sleep_time;
            st.sleep_time = sleep_us;
        });
    }

    void enforce(int sleep_us) {
        runtime_.with_lock([&](halide_profiler_state &st) { st.sleep_time = sleep_us; });
    }

    ~ScopedProfilerSleepTime() {
        runtime_.with_lock([&](halide_profiler_state &st) { st.sleep_time = prev_sleep_us_; });
    }

    ScopedProfilerSleepTime(const ScopedProfilerSleepTime &) = delete;
    ScopedProfilerSleepTime &operator=(const ScopedProfilerSleepTime &) = delete;
};

// -----------------------------------------------------------------------------
// FuncProfileMetrics fields
// -----------------------------------------------------------------------------

// One `FuncProfileMetrics` field: its `pgas_candidate_result_v1` key (after `func.`) and member
// (`real` or `count`). `per_run` fields copy a `halide_profiler_func_stats` counter that is summed
// over a Func's profiler slots and divided by the pipeline's `runs`.
struct FuncMetricField {
    const char *key;
    double FuncProfileMetrics::*real;
    uint64_t FuncProfileMetrics::*count;
    uint64_t halide_profiler_func_stats::*per_run;
    double parse_fallback;
};

#define PGAS_REAL_FIELD(name, fallback) {#name, &FuncProfileMetrics::name, nullptr, nullptr, fallback}
#define PGAS_COUNT_FIELD(name) {#name, nullptr, &FuncProfileMetrics::name, nullptr, 0.0}
#define PGAS_PER_RUN_FIELD(name) {#name, nullptr, &FuncProfileMetrics::name, &halide_profiler_func_stats::name, 0.0}

// In serialization order.
const FuncMetricField kFuncMetricFields[] = {
    PGAS_REAL_FIELD(time_ns, 0.0),
    PGAS_COUNT_FIELD(memory_peak),
    PGAS_COUNT_FIELD(stack_peak),
    PGAS_PER_RUN_FIELD(memory_total),
    PGAS_PER_RUN_FIELD(num_allocs),
    PGAS_REAL_FIELD(avg_active_threads, 1.0),
    PGAS_PER_RUN_FIELD(parallel_loops),
    PGAS_PER_RUN_FIELD(parallel_tasks),
    PGAS_PER_RUN_FIELD(points_required_at_root),
    PGAS_PER_RUN_FIELD(points_computed),
    PGAS_PER_RUN_FIELD(scalar_loads),
    PGAS_PER_RUN_FIELD(vector_loads),
    PGAS_PER_RUN_FIELD(gathers),
    PGAS_PER_RUN_FIELD(bytes_loaded),
    PGAS_PER_RUN_FIELD(scalar_stores),
    PGAS_PER_RUN_FIELD(vector_stores),
    PGAS_PER_RUN_FIELD(scatters),
    PGAS_PER_RUN_FIELD(bytes_stored),
    PGAS_PER_RUN_FIELD(realizations),
    PGAS_PER_RUN_FIELD(productions),
    PGAS_PER_RUN_FIELD(points_required_at_realization),
    PGAS_PER_RUN_FIELD(points_required_at_production),
    PGAS_PER_RUN_FIELD(points_required_inwards),
    PGAS_PER_RUN_FIELD(productions_if_inwards),
    PGAS_REAL_FIELD(device_copy_time_ns, 0.0),
    PGAS_COUNT_FIELD(device_copy_bytes),
};

#undef PGAS_REAL_FIELD
#undef PGAS_COUNT_FIELD
#undef PGAS_PER_RUN_FIELD

// Raw accumulator for rolling up multiple profiler slots sharing the same Func IR name.
struct RawFuncAccum {
    std::string func_name;
    uint64_t time = 0;
    uint64_t memory_peak = 0;
    uint64_t stack_peak = 0;
    uint64_t active_threads_num = 0;
    uint64_t active_threads_den = 0;
    uint64_t device_copy_time = 0;
    uint64_t device_copy_bytes = 0;
    FuncProfileMetrics per_run_totals;  // sums of the `per_run` fields of kFuncMetricFields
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
        a.active_threads_num += f.active_threads_numerator;
        a.active_threads_den += f.active_threads_denominator;
        for (const FuncMetricField &field : kFuncMetricFields) {
            if (field.per_run != nullptr) {
                a.per_run_totals.*field.count += f.*field.per_run;
            }
        }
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
    m.avg_active_threads = a.active_threads_den > 0 ?
                               static_cast<double>(a.active_threads_num) /
                                   static_cast<double>(a.active_threads_den) :
                               1.0;
    for (const FuncMetricField &field : kFuncMetricFields) {
        if (field.per_run != nullptr) {
            m.*field.count = a.per_run_totals.*field.count / runs;
        }
    }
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

// -----------------------------------------------------------------------------
// Isolated sub-pipelines
// -----------------------------------------------------------------------------

// Largest magnitude of a sub-pipeline bound estimate.
constexpr int64_t kMaxIsolatedEstimate = 1 << 20;

Expr clamp_estimate_i32(int64_t v) {
    return Expr(static_cast<int32_t>(std::clamp<int64_t>(v, -kMaxIsolatedEstimate, kMaxIsolatedEstimate)));
}

// Schedule of boundary stand-in `sub_node` for full-DAG Func schedule `orig`: inlined, keeping the
// `.in(consumer)` wrap edges of `orig` whose anchor and consumers are inside `sub_dag`.
FuncScheduleSpec stand_in_spec(const FuncNode &sub_node,
                               const FuncScheduleSpec *orig,
                               const FuncGraphInfo &sub_dag) {
    FuncScheduleSpec spec;
    spec.func_index = sub_node.topo_index;
    spec.func_name = sub_node.name;
    spec.placement = PlacementKind::ComputeInline;
    if (orig) {
        for (const StagingSpec &vn : orig->stagings) {
            const std::string eff_anc = vn.effective_anchor_func();
            if (vn.kind == StagingKind::WrapEdge &&
                !eff_anc.empty() && sub_dag.find_node(eff_anc) != nullptr) {
                StagingSpec kept = vn;
                std::vector<std::string> sub_cons;
                for (const std::string &cn : vn.consumer_funcs) {
                    if (sub_dag.find_node(cn) != nullptr) {
                        sub_cons.push_back(cn);
                    }
                }
                if (vn.consumer_funcs.empty() || !sub_cons.empty()) {
                    kept.consumer_funcs = std::move(sub_cons);
                    if (!kept.compute_with_peer_func.empty() &&
                        !sub_dag.find_node(kept.compute_with_peer_func)) {
                        kept.compute_with_peer_func.clear();
                    }
                    spec.stagings.push_back(std::move(kept));
                }
            }
        }
    }
    return spec;
}

// Re-places `spec` when its compute/store anchor is outside `sub_dag`, and drops compute_with
// peers outside `sub_dag`.
void detach_from_missing_anchors(FuncScheduleSpec &spec, const FuncNode &sub_node, const FuncGraphInfo &sub_dag) {
    if ((!spec.compute_at_func.empty() && !sub_dag.find_node(spec.compute_at_func)) ||
        (!spec.store_at_func.empty() && !sub_dag.find_node(spec.store_at_func))) {
        // A shared inlinable helper (`shared_helper_inline_max_ops`) anchored inside a peer
        // subgraph is inlined into this sub-pipeline instead of falling back to compiling the
        // whole pipeline.
        if (sub_node.func.get_contents().defined() && sub_node.func.can_be_inlined()) {
            spec.placement = PlacementKind::ComputeInline;
            spec.stages.clear();
        } else {
            spec.placement = PlacementKind::ComputeRoot;
        }
        spec.clear_anchors();
        spec.hoist_storage = false;
        spec.async_producer = false;
        spec.fold_storage.reset();
    }
    if (!spec.compute_with_func.empty() && !sub_dag.find_node(spec.compute_with_func)) {
        spec.compute_with_func.clear();
        spec.compute_with_var.clear();
    }
    for (StagingSpec &vn : spec.stagings) {
        if (!vn.compute_with_peer_func.empty() &&
            !sub_dag.find_node(vn.compute_with_peer_func)) {
            vn.compute_with_peer_func.clear();
        }
    }
}

// A pure Func named like external producer `ext_node` (Function `ext_fn` of the full pipeline)
// that reads one fresh ImageParam per tuple element, appended to `*boundary_params` with the full
// DAG's root-bound estimates.
Func make_boundary_stand_in(const FuncNode &ext_node,
                            int ext_idx,
                            const Function &ext_fn,
                            std::vector<ImageParam> *boundary_params) {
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
            im.dim(d).set_estimate(clamp_estimate_i32(ext_node.root_bounds[d].min_est),
                                   clamp_estimate_i32((std::max)(int64_t{1}, ext_node.root_bounds[d].extent_est)));
        }
        tuple_vals.push_back(im(p_vars));
        boundary_params->push_back(std::move(im));
    }

    Func stand_in(ext_node.name);
    if (tuple_vals.size() == 1) {
        stand_in(p_vars) = tuple_vals[0];
    } else {
        stand_in(p_vars) = Tuple(tuple_vals);
    }
    return stand_in;
}

// Gives the nodes of `sub_dag` (boundary stand-ins via `stand_in_to_orig`) the root bounds of their
// full-DAG counterparts, which see the whole pipeline's demand.
void copy_full_dag_root_bounds(const FuncGraphInfo &dag,
                               const std::map<std::string, std::string> &stand_in_to_orig,
                               FuncGraphInfo *sub_dag) {
    for (FuncNode &sn : sub_dag->nodes) {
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
}

}  // namespace

bool remap_candidate_to_isolated_subgraph(const FuncGraphInfo &sub_dag,
                                          const std::map<std::string, std::string> &stand_in_to_orig,
                                          const ScheduleTree &candidate,
                                          ScheduleTree *sub_tree_out) {
    ScheduleTree sub_tree;
    sub_tree.funcs.reserve(sub_dag.nodes.size());
    for (const FuncNode &sub_node : sub_dag.nodes) {
        auto st_it = stand_in_to_orig.find(sub_node.name);
        if (st_it != stand_in_to_orig.end()) {
            sub_tree.funcs.push_back(stand_in_spec(sub_node, candidate.find_func(st_it->second), sub_dag));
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
            aslog(2) << "ProfileGuided [Iso]: missing orig for sub_node=" << sub_node.name << "\n";
            return false;
        }
        FuncScheduleSpec spec = *orig;
        spec.func_index = sub_node.topo_index;
        if (sub_node.is_output) {
            if (spec.placement != PlacementKind::ComputeRoot) {
                spec.placement = PlacementKind::ComputeRoot;
                spec.hoist_storage = false;
                spec.async_producer = false;
                spec.fold_storage.reset();
            }
            spec.clear_anchors();
        }
        detach_from_missing_anchors(spec, sub_node, sub_dag);
        sub_tree.funcs.push_back(std::move(spec));
    }
    *sub_tree_out = std::move(sub_tree);
    return true;
}

bool try_build_isolated_subpipeline(Pipeline &cloned_full,
                                    const FuncGraphInfo &dag,
                                    const ScheduleTree &candidate,
                                    int isolated_subgraph_id,
                                    const Target &target,
                                    const HardwareProfile &hw,
                                    const TuningConfig &tuning,
                                    Pipeline *sub_pipe_out,
                                    FuncGraphInfo *sub_dag_out,
                                    ScheduleTree *sub_tree_out,
                                    std::vector<ImageParam> *boundary_params_out,
                                    std::map<std::string, std::string> *stand_in_to_orig_out) {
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
        Func stand_in = make_boundary_stand_in(ext_node, ext_idx, ext_fn, &local_boundary_params);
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
                                 clamp_estimate_i32(cut_node.root_bounds[d].min_est),
                                 clamp_estimate_i32((std::max)(int64_t{1}, cut_node.root_bounds[d].extent_est)));
        }
        sub_outputs.push_back(matched);
    }

    Pipeline sub_pipe(sub_outputs);
    FuncGraphInfo sub_dag = analyze_func_graph(sub_pipe, target, hw, tuning);
    copy_full_dag_root_bounds(dag, stand_in_to_orig, &sub_dag);

    ScheduleTree sub_tree;
    if (!remap_candidate_to_isolated_subgraph(sub_dag, stand_in_to_orig, candidate, &sub_tree)) {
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

bool can_isolate_subgraph(const Pipeline &pipeline,
                          const FuncGraphInfo &dag,
                          const ScheduleTree &candidate,
                          int subgraph_id,
                          const Target &target,
                          const HardwareProfile &hw,
                          const TuningConfig &tuning) {
    Pipeline cloned = clone_unscheduled_pipeline(pipeline);
    Pipeline sub_pipe;
    FuncGraphInfo sub_dag;
    ScheduleTree sub_tree;
    return try_build_isolated_subpipeline(cloned, dag, candidate, subgraph_id, target, hw, tuning,
                                          &sub_pipe, &sub_dag, &sub_tree, nullptr);
}

namespace {

void parse_func_metric_field(const std::string &key,
                             const std::string &val,
                             FuncProfileMetrics *func) {
    if (key == "func.func_name") {
        func->func_name = unescape_line(val);
        return;
    }
    if (!starts_with(key, "func.")) {
        return;
    }
    const std::string name = key.substr(5);
    for (const FuncMetricField &field : kFuncMetricFields) {
        if (name != field.key) {
            continue;
        }
        if (field.real != nullptr) {
            func->*field.real = parse_double_val(val, field.parse_fallback);
        } else {
            func->*field.count = parse_u64_val(val);
        }
        return;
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
    } else if (key == "budget_skipped") {
        res->budget_skipped = parse_bool_val(val);
    } else if (key == "error_message") {
        res->error_message = unescape_line(val);
    } else if (key == "wall_time_ns") {
        res->wall_time_ns = parse_double_val(val);
    } else if (key == "profiled_total_ns") {
        res->profiled_total_ns = parse_double_val(val);
    } else if (key == "compile_sec") {
        res->compile_sec = parse_double_val(val);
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
    FuncGraphInfo isolated_dag;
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

// RunGen-style benchmarking samples for at most this multiple of its minimum time.
constexpr double kCpuMaxTimeFactor = 2.0;
constexpr double kGpuMaxTimeFactor = 4.0;
// A GPU candidate faster than this launched no real work.
constexpr double kMinGpuWallNs = 1000.0;
// Profiled timing spans about `kProfiledTimingSec` in total, but each epoch at least
// `kMinProfiledEpochSec` and at most `kMaxProfiledInnerIters` calls.
constexpr double kProfiledTimingSec = 0.030;
constexpr double kMinProfiledEpochSec = 0.006;
constexpr int kMaxProfiledInnerIters = 150;
constexpr int kMinProfilerSleepUs = 10;

// Intermediate screening of CPU pipelines with at least this many Funcs skips specializations.
constexpr size_t kMinFuncsToStripSpecializations = 10;

Target sanitize_measurement_base_target(const Target &target) {
    const Target base = target.has_unknowns() ? get_target_from_environment() : target;
    return base
        .without_feature(Target::NoRuntime)
        .without_feature(Target::NoBoundsQuery)
        .without_feature(Target::Profile)
        .without_feature(Target::ProfileByTimer)
        .without_feature(Target::TraceLoads)
        .without_feature(Target::TraceStores)
        .without_feature(Target::TraceRealizations)
        .without_feature(Target::TracePipeline)
        .without_feature(Target::TraceBoundsRequired);
}

}  // namespace

ScheduleTree prepare_schedule_for_measurement(const ScheduleTree &candidate,
                                              const FuncGraphInfo &dag,
                                              const Target &base_target,
                                              bool compile_specializations) {
    ScheduleTree run_tree = candidate;
    promote_round_up_tails(run_tree, dag);
    if (!compile_specializations &&
        (base_target.has_gpu_feature() || dag.nodes.size() >= kMinFuncsToStripSpecializations)) {
        // Strip `.specialize()` branches during intermediate screening on GPU (where they multiply
        // `ptxas` time) and on large CPU pipelines; also disable CPU `PartitionLoops` splitting
        // on deep pipelines during screening so boundary-case IR blowup does not stall search.
        // Final confirmation (`compile_specializations = true`) compiles the real emitted schedule.
        const bool strip_cpu_partition =
            !base_target.has_gpu_feature() && dag.nodes.size() >= kMinFuncsToStripSpecializations;
        for (FuncScheduleSpec &lfs : run_tree.funcs) {
            lfs.stage_specializations.clear();
            for (StageScheduleSpec &lst : lfs.stages) {
                for (SplitDirective &sp : lst.splits) {
                    sp.symbolic_kind = SymbolicSplitKind::Constant;
                    sp.min_work_units = 0;
                    sp.target_tasks = 0;
                }
            }
            if (strip_cpu_partition && lfs.placement != PlacementKind::ComputeInline) {
                lfs.never_partition_all = true;
            }
        }
    }
    return run_tree;
}

Target resolve_measurement_target(const ScheduleTree &candidate,
                                  const Target &target,
                                  bool collect_profile_counters) {
    const Target base_target = sanitize_measurement_base_target(target);
    if (!collect_profile_counters) {
        return base_target;
    }
    const HardwareCapabilities run_caps = HardwareCapabilities::from_target(base_target);
    if (schedule_uses_profiler_incompatible_feature(candidate, run_caps)) {
        return base_target;
    }
    return base_target.with_feature(Target::Profile);
}

namespace {

// Clones or isolates `pipeline`, applies `candidate`, binds IO buffers, and JIT-compiles into `*exec_out`; returns false on bounds/OOM error.
bool prepare_candidate_execution_pipeline(const Pipeline &pipeline,
                                          const ScheduleTree &candidate,
                                          const FuncGraphInfo &dag,
                                          const Target &target,
                                          const HardwareProfile &hw,
                                          const Options &options,
                                          bool collect_profile_counters,
                                          int isolated_subgraph_id,
                                          bool reuse_bound_inputs,
                                          PreparedCandidateExecution *exec_out,
                                          CandidateRunResult *result_out) {
    if (!reuse_bound_inputs) {
        exec_out->pipeline_param_guard = ScopedParameterBindings(pipeline);
    }

    const Target host_or_target = target.has_unknowns() ? get_host_target() : target;
    const Target base_target = sanitize_measurement_base_target(host_or_target);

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
    const FuncGraphInfo &active_dag = use_isolated ? exec_out->isolated_dag : dag;
    const ScheduleTree &active_tree = use_isolated ? exec_out->isolated_tree : candidate;

    if (use_isolated) {
        exec_out->isolated_param_guard = ScopedParameterBindings(exec_out->active_pipe);
    }

    exec_out->run_target =
        resolve_measurement_target(active_tree, base_target, collect_profile_counters);
    // Compile exactly what would be emitted: codegen-time tail canonicalization applies here.
    ScheduleTree run_tree = prepare_schedule_for_measurement(
        active_tree, active_dag, base_target, options.compile_specializations);
    run_tree.apply_to_pipeline(exec_out->active_pipe, exec_out->run_target);
    configure_runner_handlers(exec_out->active_pipe, exec_out->ctx, options.memory_limit_bytes);

    if (use_isolated) {
        // A sub-pipeline output that is an intermediate of the full pipeline is realized there in
        // a padded allocation; size its output buffer to what the schedule computes (RoundUp tails
        // write past the required region), not to the exact required region.
        for (FuncNode &sn : exec_out->isolated_dag.nodes) {
            const FuncNode *orig = dag.find_node(sn.name);
            const FuncScheduleSpec *spec = run_tree.find_func(sn.name);
            if (!sn.is_output || orig == nullptr || orig->is_output || spec == nullptr) {
                continue;
            }
            std::vector<int64_t> required;
            for (const DimBound &db : sn.root_bounds) {
                required.push_back(db.extent_est);
            }
            const std::vector<int64_t> computed =
                round_up_computed_extents(*spec, sn.func.args(), required);
            for (size_t d = 0; d < sn.root_bounds.size(); ++d) {
                sn.root_bounds[d].extent_est = computed[d];
            }
        }
    }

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
                          double *min_wall_ns_out) {
    double min_wall_ns = (std::numeric_limits<double>::infinity)();
    for (int epoch = 0; epoch < num_epochs; ++epoch) {
        if (inner_iters == 1 && epoch > 0) {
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

// Wall-clock timing without profiler counters.
bool time_like_rungen(PreparedCandidateExecution &exec,
                      Realization &output_realization,
                      const Options &options,
                      int num_warmups,
                      CandidateRunResult *result_out) {
    // Wall-clock ranking uses exactly the protocol of the ground truth (RunGen): Halide's
    // adaptive benchmark loop over back-to-back calls, each followed by a device sync, sampled
    // until the best and third-best samples agree within its accuracy bound. This also absorbs
    // GPU clock ramp-up after idle compile gaps, which fixed-count epochs do not.
    double t1_sec = 0.0;
    if (!run_warmup_calibration(exec, output_realization, num_warmups, &t1_sec)) {
        return finalize_runner_failure(exec.ctx, result_out);
    }
    Halide::Tools::BenchmarkConfig config;
    const bool is_gpu = exec.run_target.has_gpu_feature();
    config.min_time = is_gpu ? options.tuning.search.gpu_timing_min_sec :
                               options.tuning.search.timing_min_sec;
    config.max_time = (is_gpu ? kGpuMaxTimeFactor : kCpuMaxTimeFactor) * config.min_time;
    const int sync_batch =
        (is_gpu && options.tuning.search.gpu_isolated_sync_batch > 1 &&
         t1_sec > 0.0 && t1_sec < options.tuning.search.gpu_isolated_sync_batch_max_sec) ?
            options.tuning.search.gpu_isolated_sync_batch :
            1;
    bool run_ok = true;
    const Halide::Tools::BenchmarkResult bench = Halide::Tools::benchmark(
        [&]() {
            if (!run_ok) {
                return;
            }
            for (int b = 0; b < sync_batch; ++b) {
                exec.active_pipe.realize(&exec.ctx, output_realization, exec.run_target);
                if (exec.ctx.had_error.load(std::memory_order_acquire) ||
                    exec.ctx.out_of_memory.load(std::memory_order_relaxed)) {
                    run_ok = false;
                    return;
                }
            }
            run_ok = sync_output_buffers(exec.io.output_buffers, exec.ctx);
        },
        config);
    if (!run_ok) {
        return finalize_runner_failure(exec.ctx, result_out);
    }
    const double min_wall_ns = (bench.wall_time / static_cast<double>(sync_batch)) * 1e9;
    if (exec.run_target.has_gpu_feature() && min_wall_ns < kMinGpuWallNs) {
        result_out->error_message = "Degenerate zero-launch GPU schedule";
        return false;
    }

    result_out->wall_time_ns = min_wall_ns;
    result_out->memory_peak_bytes = exec.ctx.peak_bytes.load(std::memory_order_relaxed);
    result_out->succeeded = true;
    return true;
}

// Warmup, then `num_epochs` timed epochs inside a `ProfilerScope` that collects the per-Func
// counters.
bool time_with_profiler(PreparedCandidateExecution &exec,
                        Realization &output_realization,
                        CacheScrubber &scrubber,
                        const Options &options,
                        int num_epochs,
                        int num_warmups,
                        CandidateRunResult *result_out) {
    const JitProfilerRuntime profiler(exec.run_target);
    const int sleep_us = (std::max)(kMinProfilerSleepUs, options.tuning.search.profiler_sleep_us);
    ScopedProfilerSleepTime sleep_guard(profiler, sleep_us);

    double t1_sec = 0.0;
    const bool warmup_ok = run_warmup_calibration(exec, output_realization, num_warmups, &t1_sec);
    profiler.clear_instances();
    if (!warmup_ok) {
        return finalize_runner_failure(exec.ctx, result_out);
    }

    const double per_epoch_prof_sec =
        (std::max)(kMinProfiledEpochSec, kProfiledTimingSec / static_cast<double>(num_epochs));
    const int inner_iters = compute_calibrated_inner_iters(t1_sec, per_epoch_prof_sec, kMaxProfiledInnerIters);

    profiler.reset();
    sleep_guard.enforce(sleep_us);
    scrubber.scrub();

    double min_wall_ns = (std::numeric_limits<double>::infinity)();
    bool epochs_ok = false;
    {
        ProfilerScope scope(exec.active_pipe);
        epochs_ok = run_timed_epoch_loop(exec, scrubber, output_realization, num_epochs, inner_iters, &min_wall_ns);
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

// Runs warmup calibration and timed epochs (inside `ProfilerScope` when `collect_profile_counters` is true), populating `*result_out`.
bool execute_calibrated_timing_epochs(PreparedCandidateExecution &exec,
                                      const HardwareProfile &hw,
                                      const Options &options,
                                      bool collect_profile_counters,
                                      CandidateRunResult *result_out) {
    Realization output_realization(exec.io.output_buffers);
    CacheScrubber scrubber(hw, options.tuning.search.llc_scrub_multiplier);

    const int num_epochs = (std::max)(1, options.profile_runs);
    const int num_warmups = (std::max)(0, options.warmup_runs);

    if (!collect_profile_counters || !exec.run_target.has_feature(Target::Profile)) {
        return time_like_rungen(exec, output_realization, options, num_warmups, result_out);
    }
    return time_with_profiler(exec, output_realization, scrubber, options, num_epochs, num_warmups, result_out);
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
    oss << "budget_skipped=" << (budget_skipped ? 1 : 0) << "\n";
    oss << "error_message=" << escape_line(error_message) << "\n";
    oss << "wall_time_ns=" << wall_time_ns << "\n";
    oss << "profiled_total_ns=" << profiled_total_ns << "\n";
    oss << "compile_sec=" << compile_sec << "\n";
    oss << "total_samples=" << total_samples << "\n";
    oss << "memory_peak_bytes=" << memory_peak_bytes << "\n";
    oss << "num_funcs=" << func_metrics.size() << "\n";

    for (const auto &[key, m] : func_metrics) {
        const std::string &fname = m.func_name.empty() ? key : m.func_name;
        oss << "func.begin=" << escape_line(key) << "\n";
        oss << "func.func_name=" << escape_line(fname) << "\n";
        for (const FuncMetricField &field : kFuncMetricFields) {
            oss << "func." << field.key << "=";
            if (field.real != nullptr) {
                oss << m.*field.real;
            } else {
                oss << m.*field.count;
            }
            oss << "\n";
        }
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
    const FuncGraphInfo &dag,
    const Target &target,
    const HardwareProfile &hw,
    const Options &options,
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
        [[maybe_unused]] ScopedHighResTimer timer_guard;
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
                const JitProfilerRuntime profiler(run_target);
                if (halide_profiler_state *st = profiler.state()) {
                    st->instances = nullptr;
                }
                profiler.reset();
            }
        } profiler_cleanup;

        const auto t_compile0 = std::chrono::steady_clock::now();
        if (!prepare_candidate_execution_pipeline(
                pipeline, candidate, dag, target, hw, options,
                collect_profile_counters, isolated_subgraph_id, reuse_bound_inputs,
                &exec, &result)) {
            return result;
        }
        result.compile_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_compile0).count();
        if (on_compiled_wait_for_go && !on_compiled_wait_for_go()) {
            result.timed_out = true;
            result.budget_skipped = true;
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

namespace {

bool is_element_finite(const halide_type_t &ht, const uint8_t *ptr) {
    if (ht.code == halide_type_float) {
        if (ht.bits == 32) {
            return std::isfinite(load_typed<float>(ptr));
        }
        if (ht.bits == 64) {
            return std::isfinite(load_typed<double>(ptr));
        }
        if (ht.bits == 16) {
            return (load_typed<uint16_t>(ptr) & 0x7c00u) != 0x7c00u;
        }
    } else if (ht.code == halide_type_bfloat && ht.bits == 16) {
        return (load_typed<uint16_t>(ptr) & 0x7f80u) != 0x7f80u;
    }
    return true;
}

bool buffer_has_all_finite_elements(Buffer<> &buf) {
    if (!buf.defined()) {
        return false;
    }
    if (buf.device_dirty()) {
        if (buf.copy_to_host() != 0) {
            return false;
        }
    }
    const halide_buffer_t *raw = buf.raw_buffer();
    if (raw == nullptr || raw->host == nullptr) {
        return false;
    }
    const halide_type_t ht = raw->type;
    if (ht.code != halide_type_float && ht.code != halide_type_bfloat) {
        return true;
    }
    const int elem_bytes = (std::max)(1, ht.bytes());
    const int dims = raw->dimensions;
    if (dims == 0) {
        return is_element_finite(ht, raw->host);
    }
    for (int d = 0; d < dims; ++d) {
        if (raw->dim[d].extent <= 0) {
            return true;
        }
    }

    std::vector<int> idx(static_cast<size_t>(dims), 0);
    while (true) {
        int64_t elem_offset = 0;
        for (int d = 0; d < dims; ++d) {
            elem_offset += static_cast<int64_t>(idx[static_cast<size_t>(d)]) *
                           static_cast<int64_t>(raw->dim[d].stride);
        }
        if (!is_element_finite(ht, raw->host + elem_offset * elem_bytes)) {
            return false;
        }
        int carry = 0;
        while (carry < dims) {
            ++idx[static_cast<size_t>(carry)];
            if (idx[static_cast<size_t>(carry)] < raw->dim[carry].extent) {
                break;
            }
            idx[static_cast<size_t>(carry)] = 0;
            ++carry;
        }
        if (carry == dims) {
            break;
        }
    }
    return true;
}

}  // namespace

bool confirm_polymorphic_schedule_regimes(const Pipeline &pipeline,
                                          const FuncGraphInfo &dag,
                                          const ScheduleTree &candidate,
                                          const Target &target,
                                          const Options &options) {
    if (!pipeline.defined()) {
        return false;
    }

    const Target run_target = sanitize_measurement_base_target(
        target.has_unknowns() ? get_host_target() : target);

    if (run_target.has_gpu_feature() || !can_host_jit_execute(run_target)) {
        return true;
    }

    bool any_output = false;
    bool can_tiny_roi = (dag.max_pyramid_depth == 0) && pipeline.requirements().empty();
    bool has_symbolic_spatial = false;
    bool can_interleaved_hwc = true;
    for (const FuncNode &fn : dag.nodes) {
        if (fn.is_extern || (fn.is_output && fn.has_user_specializations)) {
            return true;
        }
        if (!fn.is_output) {
            continue;
        }
        any_output = true;
        if (fn.root_bounds.empty()) {
            can_tiny_roi = false;
        }
        for (size_t d = 0; d < fn.root_bounds.size() && d < 2; ++d) {
            if (!fn.root_bounds[d].is_constant) {
                has_symbolic_spatial = true;
            }
        }

        const auto &out_params = fn.func.output_buffers();
        if (fn.root_bounds.size() != 3 || fn.num_tuple_elements != 1 || out_params.empty() ||
            !out_params[0].defined() || out_params[0].dimensions() != 3 ||
            fn.root_bounds[2].extent_est < 2 || fn.root_bounds[2].extent_est > 4 ||
            out_params[0].stride_constraint(0).defined() ||
            out_params[0].stride_constraint(1).defined()) {
            can_interleaved_hwc = false;
        } else if (out_params[0].stride_constraint(2).defined()) {
            auto st2 = as_const_int(simplify(out_params[0].stride_constraint(2)));
            if (!st2 || *st2 != 1) {
                can_interleaved_hwc = false;
            }
        }
    }
    can_tiny_roi = can_tiny_roi && any_output && has_symbolic_spatial;
    can_interleaved_hwc = can_interleaved_hwc && any_output;
    if (!can_tiny_roi && !can_interleaved_hwc) {
        return true;
    }

    try {
        ScopedParameterBindings param_guard(pipeline);
        Pipeline cloned = clone_unscheduled_pipeline(pipeline);
        ScheduleTree run_tree = prepare_schedule_for_measurement(
            candidate, dag, run_target, /*compile_specializations=*/true);
        run_tree.apply_to_pipeline(cloned, run_target);

        RunnerJITUserContext ctx;
        configure_runner_handlers(cloned, ctx, options.memory_limit_bytes);
        cloned.compile_jit(run_target);

        auto verify_regime = [&](bool interleaved_hwc, const std::vector<int> &spatial_override) -> bool {
            ctx.had_error.store(false, std::memory_order_relaxed);
            ctx.out_of_memory.store(false, std::memory_order_relaxed);
            {
                std::scoped_lock<std::mutex> lk(ctx.err_mutex);
                ctx.error_msg.clear();
            }

            PreparedPipelineIO io = prepare_regime_pipeline_io(
                cloned, dag, run_target, options, interleaved_hwc, spatial_override);
            if (ctx.had_error.load(std::memory_order_acquire) ||
                ctx.out_of_memory.load(std::memory_order_relaxed) ||
                io.output_buffers.empty()) {
                return false;
            }

            Realization out_r(io.output_buffers);
            cloned.realize(&ctx, out_r, run_target);
            if (ctx.had_error.load(std::memory_order_acquire) ||
                ctx.out_of_memory.load(std::memory_order_relaxed) ||
                !sync_output_buffers(io.output_buffers, ctx)) {
                return false;
            }
            for (Buffer<> &ob : io.output_buffers) {
                if (!buffer_has_all_finite_elements(ob)) {
                    return false;
                }
            }
            return true;
        };

        if (can_tiny_roi && !verify_regime(/*interleaved_hwc=*/false, {17, 19})) {
            aslog(1) << "ProfileGuided [Confirm]: candidate failed TinyROI (17x19) regime check ("
                     << ctx.get_error_string() << ")\n";
            return false;
        }
        if (can_interleaved_hwc && !verify_regime(/*interleaved_hwc=*/true, {})) {
            aslog(1) << "ProfileGuided [Confirm]: candidate failed InterleavedHWC regime check ("
                     << ctx.get_error_string() << ")\n";
            return false;
        }
        return true;
    } catch (const Halide::Error &e) {
        aslog(1) << "ProfileGuided [Confirm]: regime confirmation threw Halide::Error ("
                 << e.what() << ")\n";
        return false;
    } catch (const std::exception &e) {
        aslog(1) << "ProfileGuided [Confirm]: regime confirmation threw exception ("
                 << e.what() << ")\n";
        return false;
    } catch (...) {
        return false;
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
