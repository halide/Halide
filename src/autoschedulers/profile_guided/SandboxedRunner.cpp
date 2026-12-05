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
    std::string t = trim_ws(v);
    if (t == "inf" || t == "+inf" || t == "Infinity") {
        return std::numeric_limits<double>::infinity();
    }
    if (t == "-inf" || t == "-Infinity") {
        return -std::numeric_limits<double>::infinity();
    }
    if (t == "nan" || t == "NaN") {
        return std::numeric_limits<double>::quiet_NaN();
    }
    std::istringstream iss(t);
    iss.imbue(std::locale::classic());
    double out = fallback;
    if (!(iss >> out)) {
        return fallback;
    }
    return out;
}

// Minimal fallback parser when a custom `exec_hook` script emits flat JSON
// (e.g. {"succeeded": true, "wall_time_ns": 12345.0}) instead of key=value lines.
CandidateRunResult parse_minimal_json_result(const std::string &json) {
    CandidateRunResult res;
    auto find_field = [&](const char *key) -> std::optional<std::string> {
        std::string quoted = std::string("\"") + key + "\"";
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
    };

    if (auto v = find_field("succeeded")) {
        res.succeeded = parse_bool_val(*v);
    }
    if (auto v = find_field("timed_out")) {
        res.timed_out = parse_bool_val(*v);
    }
    if (auto v = find_field("out_of_memory")) {
        res.out_of_memory = parse_bool_val(*v);
    }
    if (auto v = find_field("error_message")) {
        res.error_message = *v;
    }
    if (auto v = find_field("wall_time_ns")) {
        res.wall_time_ns = parse_double_val(*v);
    }
    if (auto v = find_field("profiled_total_ns")) {
        res.profiled_total_ns = parse_double_val(*v);
    }
    if (auto v = find_field("total_samples")) {
        res.total_samples = parse_u64_val(*v);
    }
    if (auto v = find_field("memory_peak_bytes")) {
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

        if (size > std::numeric_limits<size_t>::max() - 256) {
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

void extract_profiler_stats(const halide_profiler_pipeline_stats *p,
                            CandidateRunResult *result) {
    if (!p || !result) {
        return;
    }

    const uint64_t runs = static_cast<uint64_t>(std::max(1, p->runs));
    const uint64_t billed_runs = static_cast<uint64_t>(std::max(1, p->billed_runs));

    result->total_samples = static_cast<uint64_t>(std::max(0, p->samples));
    result->memory_peak_bytes = std::max(result->memory_peak_bytes, p->memory_peak);
    result->profiled_total_ns = static_cast<double>(p->time) / static_cast<double>(billed_runs);

    auto resolve_ir_name = [&](int idx) -> std::string {
        if (idx < 0 || idx >= p->num_funcs) {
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
    };

    std::map<std::string, RawFuncAccum> accum_map;

    for (int i = 0; i < p->num_funcs; ++i) {
        const halide_profiler_func_stats &f = p->funcs[i];
        if (f.kind == halide_profiler_func_kind_func ||
            f.kind == halide_profiler_func_kind_allocation) {
            const std::string key = resolve_ir_name(i);
            if (key.empty()) {
                continue;
            }
            RawFuncAccum &a = accum_map[key];
            a.func_name = key;
            a.time += f.time;
            a.memory_peak = std::max(a.memory_peak, f.memory_peak);
            a.stack_peak = std::max(a.stack_peak, f.stack_peak);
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
        } else if (f.kind == halide_profiler_func_kind_copy_to_host ||
                   f.kind == halide_profiler_func_kind_copy_to_device) {
            const std::string owner = resolve_ir_name(f.buffer_func_id);
            if (owner.empty()) {
                continue;
            }
            RawFuncAccum &a = accum_map[owner];
            if (a.func_name.empty()) {
                a.func_name = owner;
            }
            a.device_copy_time += f.time;
            a.device_copy_bytes += (f.bytes_loaded + f.bytes_stored);
        }
    }

    for (const auto &[name, a] : accum_map) {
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
        result->func_metrics[name] = std::move(m);
    }
}

// Attempt to build an isolated sub-Pipeline when `isolated_subgraph_id` has no
// external Func dependencies; otherwise returns false so the caller runs the
// full cloned pipeline with baseline upstream schedules.
bool try_build_isolated_subpipeline(Pipeline &cloned_full,
                                    const DAGInfo &dag,
                                    const ScheduleTree &candidate,
                                    int isolated_subgraph_id,
                                    const Target &target,
                                    const HardwareProfile &hw,
                                    const PGASTuningConfig &tuning,
                                    Pipeline *sub_pipe_out,
                                    DAGInfo *sub_dag_out,
                                    ScheduleTree *sub_tree_out) {
    if (isolated_subgraph_id < 0 ||
        isolated_subgraph_id >= static_cast<int>(dag.subgraphs.size())) {
        return false;
    }
    const Subgraph &sg = dag.subgraphs[isolated_subgraph_id];
    if (!sg.external_producer_indices.empty() || sg.root_cut_func_indices.empty()) {
        return false;
    }

    std::vector<Func> sub_outputs;
    sub_outputs.reserve(sg.root_cut_func_indices.size());
    const size_t total_funcs = dag.nodes.size();

    for (int idx : sg.root_cut_func_indices) {
        if (idx < 0 || static_cast<size_t>(idx) >= total_funcs) {
            return false;
        }
        const std::string &wanted_name = dag.nodes[idx].name;
        Func matched;
        Func direct = cloned_full.get_func(static_cast<size_t>(idx));
        if (direct.defined() && direct.name() == wanted_name) {
            matched = direct;
        } else {
            for (size_t k = 0; k < total_funcs; ++k) {
                Func f = cloned_full.get_func(k);
                if (f.defined() && f.name() == wanted_name) {
                    matched = f;
                    break;
                }
            }
        }
        if (!matched.defined()) {
            return false;
        }
        sub_outputs.push_back(matched);
    }

    Pipeline sub_pipe(sub_outputs);
    DAGInfo sub_dag = analyze_dag(sub_pipe, target, hw, tuning);

    ScheduleTree sub_tree;
    sub_tree.funcs.reserve(sub_dag.nodes.size());
    for (const FuncNode &sub_node : sub_dag.nodes) {
        const FuncScheduleSpec *orig = candidate.find_func(sub_node.name);
        if (!orig) {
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
        sub_tree.funcs.push_back(std::move(spec));
    }

    *sub_pipe_out = std::move(sub_pipe);
    *sub_dag_out = std::move(sub_dag);
    *sub_tree_out = std::move(sub_tree);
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

    // Preserve external Parameter constraints, estimates, and bound scalar values
    // across .hlpipe serialization (Serialize::ExternalParameter stores only type/dims/name).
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
        } else {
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

    return oss.str();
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
};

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
        } else if (arg[i] == '"') {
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

CandidateRunResult spawn_worker_process(const std::string &worker_bin,
                                        const std::string &hlpipe_path,
                                        const std::string &req_path,
                                        const std::string &res_path,
                                        uint64_t memory_limit_bytes,
                                        double timeout_sec) {
    CandidateRunResult res;

    UniqueWinHandle job(CreateJobObjectA(nullptr, nullptr));
    if (job.h != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
        if (memory_limit_bytes > 0) {
            // Add compiler/JIT commit headroom so Halide.dll + LLVM ORC can compile
            // the pipeline while custom_malloc enforces the exact byte cap on buffers.
            constexpr uint64_t kJitHeadroomBytes = 512ULL * 1024ULL * 1024ULL;
            const uint64_t proc_cap = memory_limit_bytes + kJitHeadroomBytes;
            jeli.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
            jeli.ProcessMemoryLimit = static_cast<SIZE_T>(
                std::min<uint64_t>(proc_cap, std::numeric_limits<SIZE_T>::max()));
        }
        SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }

    std::string cmdline = quote_win32_arg(worker_bin) + " " +
                          quote_win32_arg(hlpipe_path) + " " +
                          quote_win32_arg(req_path) + " " +
                          quote_win32_arg(res_path);
    std::vector<char> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back('\0');

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    BOOL created = CreateProcessA(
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
        res.succeeded = false;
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

    DWORD timeout_ms = INFINITE;
    if (timeout_sec > 0.0) {
        const double clamped_ms = std::clamp(timeout_sec * 1000.0, 10.0, 3600000.0);
        timeout_ms = static_cast<DWORD>(clamped_ms);
    }

    const DWORD wait_rc = WaitForSingleObject(proc_handle.h, timeout_ms);
    if (wait_rc == WAIT_TIMEOUT) {
        if (job.h != nullptr) {
            TerminateJobObject(job.h, 1);
        }
        TerminateProcess(proc_handle.h, 1);
        WaitForSingleObject(proc_handle.h, 2000);
        res.succeeded = false;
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

    res.succeeded = false;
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

#else  // POSIX

CandidateRunResult spawn_worker_process(const std::string &worker_bin,
                                        const std::string &hlpipe_path,
                                        const std::string &req_path,
                                        const std::string &res_path,
                                        uint64_t memory_limit_bytes,
                                        double timeout_sec) {
    CandidateRunResult res;

    const pid_t pid = fork();
    if (pid < 0) {
        res.succeeded = false;
        res.error_message = std::string("fork() failed: ") + std::strerror(errno);
        return res;
    }

    if (pid == 0) {
        setpgid(0, 0);

        // Suppress core dumps for sandboxed candidate crashes.
        struct rlimit core_rl{};
        core_rl.rlim_cur = 0;
        core_rl.rlim_max = 0;
        setrlimit(RLIMIT_CORE, &core_rl);

#if defined(__linux__) && !defined(HALIDE_INTERNAL_USING_ASAN)
        if (memory_limit_bytes > 0) {
            // Allow virtual address space for shared libraries, thread stacks, and LLVM JIT.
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

    const auto start = std::chrono::steady_clock::now();
    int status = 0;
    int sleep_ms = 1;

    while (true) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            break;
        }
        if (w < 0 && errno != EINTR) {
            break;
        }

        if (timeout_sec > 0.0) {
            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (elapsed >= timeout_sec) {
                kill(-pid, SIGKILL);
                kill(pid, SIGKILL);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                }
                res.succeeded = false;
                res.timed_out = true;
                res.error_message = "Worker timed out after " + std::to_string(timeout_sec) + " s";
                return res;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        if (sleep_ms < 5) {
            ++sleep_ms;
        }
    }

    std::string res_text;
    if (try_read_text_file(res_path, &res_text) && !trim_ws(res_text).empty()) {
        return CandidateRunResult::deserialize_text(res_text);
    }

    res.succeeded = false;
    if (WIFSIGNALED(status)) {
        const int sig = WTERMSIG(status);
        res.error_message = "Worker terminated by signal " + std::to_string(sig);
        if (memory_limit_bytes > 0 && (sig == SIGABRT || sig == SIGKILL || sig == SIGSEGV)) {
            res.out_of_memory = true;
        }
    } else if (WIFEXITED(status)) {
        res.error_message = "Worker exited with status " + std::to_string(WEXITSTATUS(status)) +
                            " without writing result";
    } else {
        res.error_message = "Worker exited abnormally";
    }
    return res;
}

#endif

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
        if (line.empty() || line[0] == '#') {
            continue;
        }
        if (line == "pgas_candidate_result_v1") {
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
            continue;
        }

        if (in_func) {
            if (key == "func.func_name") {
                cur_func.func_name = unescape_line(val);
            } else if (key == "func.time_ns") {
                cur_func.time_ns = parse_double_val(val);
            } else if (key == "func.memory_peak") {
                cur_func.memory_peak = parse_u64_val(val);
            } else if (key == "func.stack_peak") {
                cur_func.stack_peak = parse_u64_val(val);
            } else if (key == "func.memory_total") {
                cur_func.memory_total = parse_u64_val(val);
            } else if (key == "func.num_allocs") {
                cur_func.num_allocs = parse_u64_val(val);
            } else if (key == "func.avg_active_threads") {
                cur_func.avg_active_threads = parse_double_val(val, 1.0);
            } else if (key == "func.parallel_loops") {
                cur_func.parallel_loops = parse_u64_val(val);
            } else if (key == "func.parallel_tasks") {
                cur_func.parallel_tasks = parse_u64_val(val);
            } else if (key == "func.points_required_at_root") {
                cur_func.points_required_at_root = parse_u64_val(val);
            } else if (key == "func.points_computed") {
                cur_func.points_computed = parse_u64_val(val);
            } else if (key == "func.scalar_loads") {
                cur_func.scalar_loads = parse_u64_val(val);
            } else if (key == "func.vector_loads") {
                cur_func.vector_loads = parse_u64_val(val);
            } else if (key == "func.gathers") {
                cur_func.gathers = parse_u64_val(val);
            } else if (key == "func.bytes_loaded") {
                cur_func.bytes_loaded = parse_u64_val(val);
            } else if (key == "func.scalar_stores") {
                cur_func.scalar_stores = parse_u64_val(val);
            } else if (key == "func.vector_stores") {
                cur_func.vector_stores = parse_u64_val(val);
            } else if (key == "func.scatters") {
                cur_func.scatters = parse_u64_val(val);
            } else if (key == "func.bytes_stored") {
                cur_func.bytes_stored = parse_u64_val(val);
            } else if (key == "func.realizations") {
                cur_func.realizations = parse_u64_val(val);
            } else if (key == "func.productions") {
                cur_func.productions = parse_u64_val(val);
            } else if (key == "func.points_required_at_realization") {
                cur_func.points_required_at_realization = parse_u64_val(val);
            } else if (key == "func.points_required_at_production") {
                cur_func.points_required_at_production = parse_u64_val(val);
            } else if (key == "func.points_required_inwards") {
                cur_func.points_required_inwards = parse_u64_val(val);
            } else if (key == "func.productions_if_inwards") {
                cur_func.productions_if_inwards = parse_u64_val(val);
            } else if (key == "func.device_copy_time_ns") {
                cur_func.device_copy_time_ns = parse_double_val(val);
            } else if (key == "func.device_copy_bytes") {
                cur_func.device_copy_bytes = parse_u64_val(val);
            }
        } else {
            if (key == "succeeded") {
                res.succeeded = parse_bool_val(val);
            } else if (key == "timed_out") {
                res.timed_out = parse_bool_val(val);
            } else if (key == "out_of_memory") {
                res.out_of_memory = parse_bool_val(val);
            } else if (key == "error_message") {
                res.error_message = unescape_line(val);
            } else if (key == "wall_time_ns") {
                res.wall_time_ns = parse_double_val(val);
            } else if (key == "profiled_total_ns") {
                res.profiled_total_ns = parse_double_val(val);
            } else if (key == "total_samples") {
                res.total_samples = parse_u64_val(val);
            } else if (key == "memory_peak_bytes") {
                res.memory_peak_bytes = parse_u64_val(val);
            }
        }
    }

    commit_func();
    return res;
}

// -----------------------------------------------------------------------------
// In-process candidate evaluation
// -----------------------------------------------------------------------------

CandidateRunResult evaluate_candidate_in_process(const Pipeline &pipeline,
                                                 const ScheduleTree &candidate,
                                                 const DAGInfo &dag,
                                                 const Target &target,
                                                 const HardwareProfile &hw,
                                                 const PGASOptions &options,
                                                 bool collect_profile_counters,
                                                 int isolated_subgraph_id,
                                                 bool reuse_bound_inputs) {
    CandidateRunResult result;

    if (!pipeline.defined()) {
        result.succeeded = false;
        result.error_message = "Pipeline is undefined";
        return result;
    }

    std::string jit_reason;
    if (!can_host_jit_execute(target, &jit_reason)) {
        result.succeeded = false;
        result.error_message = std::move(jit_reason);
        return result;
    }

    try {
        ScopedHighResTimer timer_guard;
        ScopedParameterBindings param_guard;
        if (!reuse_bound_inputs) {
            param_guard = ScopedParameterBindings(pipeline);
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
        DAGInfo isolated_dag;
        ScheduleTree isolated_tree;
        const bool use_isolated = try_build_isolated_subpipeline(
            cloned, dag, candidate, isolated_subgraph_id, base_target, hw, options.tuning,
            &isolated_pipe, &isolated_dag, &isolated_tree);

        Pipeline &active_pipe = use_isolated ? isolated_pipe : cloned;
        const DAGInfo &active_dag = use_isolated ? isolated_dag : dag;
        const ScheduleTree &active_tree = use_isolated ? isolated_tree : candidate;

        ScopedParameterBindings sub_guard;
        if (use_isolated) {
            sub_guard = ScopedParameterBindings(active_pipe);
        }

        const Target run_target = collect_profile_counters ?
                                      base_target.with_feature(Target::Profile) :
                                      base_target;

        active_tree.apply_to_pipeline(active_pipe, run_target);

        RunnerJITUserContext ctx;
        configure_runner_handlers(active_pipe, ctx, options.memory_limit_bytes);

        PreparedPipelineIO io = prepare_pipeline_io(
            active_pipe, active_dag, run_target, options, /*use_proxy_scale=*/false);

        if (ctx.had_error.load(std::memory_order_acquire) ||
            ctx.out_of_memory.load(std::memory_order_relaxed)) {
            result.succeeded = false;
            result.out_of_memory = ctx.out_of_memory.load(std::memory_order_relaxed);
            result.error_message = ctx.get_error_string();
            if (result.error_message.empty() && result.out_of_memory) {
                result.error_message = "Candidate exceeded memory limit during input bounds inference";
            }
            return result;
        }

        active_pipe.compile_jit(run_target);
        Realization output_realization(io.output_buffers);
        CacheScrubber scrubber(hw, options.tuning.search.llc_scrub_multiplier);

        const int num_epochs = std::max(1, options.profile_runs);
        const int num_warmups = std::max(0, options.warmup_runs);

        auto finalize_failure = [&]() -> CandidateRunResult {
            result.succeeded = false;
            result.out_of_memory = ctx.out_of_memory.load(std::memory_order_relaxed);
            result.memory_peak_bytes = std::max(
                result.memory_peak_bytes, ctx.peak_bytes.load(std::memory_order_relaxed));
            result.error_message = ctx.get_error_string();
            if (result.error_message.empty()) {
                result.error_message = result.out_of_memory ?
                                           "Candidate exceeded memory_limit_bytes" :
                                           "Candidate runtime error";
            }
            return result;
        };

        if (collect_profile_counters) {
            using GetStateFn = halide_profiler_state *(*)();
            using LockFn = void (*)(halide_profiler_state *);
            using ResetFn = void (*)();

            auto get_state = reinterpret_cast<GetStateFn>(
                JITSharedRuntime::find_symbol(run_target, "halide_profiler_get_state"));
            auto lock_state = reinterpret_cast<LockFn>(
                JITSharedRuntime::find_symbol(run_target, "halide_profiler_lock"));
            auto unlock_state = reinterpret_cast<LockFn>(
                JITSharedRuntime::find_symbol(run_target, "halide_profiler_unlock"));
            auto reset_profiler = reinterpret_cast<ResetFn>(
                JITSharedRuntime::find_symbol(run_target, "halide_profiler_reset"));

            const int sleep_us = std::max(10, options.tuning.search.profiler_sleep_us);
            halide_profiler_state *prof_state = get_state ? get_state() : nullptr;
            ScopedProfilerSleepTime sleep_guard(prof_state, lock_state, unlock_state, sleep_us);

            // Warmup & single-call calibration outside ProfilerScope.
            const int pre_calls = std::max(1, num_warmups);
            double t1_sec = 0.0;
            for (int w = 0; w < pre_calls; ++w) {
                const auto w0 = std::chrono::steady_clock::now();
                active_pipe.realize(&ctx, output_realization, run_target);
                if (ctx.had_error.load(std::memory_order_acquire) ||
                    ctx.out_of_memory.load(std::memory_order_relaxed) ||
                    !sync_output_buffers(io.output_buffers, ctx)) {
                    return finalize_failure();
                }
                const auto w1 = std::chrono::steady_clock::now();
                t1_sec = std::chrono::duration<double>(w1 - w0).count();
            }

            // Size per-epoch iterations so total profiled execution across all epochs
            // spans ~30 ms (~150 samples at 200 us) without burning excessive wall time.
            const double per_epoch_prof_sec = std::max(0.006, 0.030 / static_cast<double>(num_epochs));
            int inner_iters = 1;
            if (t1_sec < per_epoch_prof_sec) {
                const double raw = std::ceil(per_epoch_prof_sec / std::max(t1_sec, 1e-6));
                inner_iters = static_cast<int>(std::clamp(raw, 1.0, 150.0));
            }

            if (reset_profiler) {
                reset_profiler();
            }
            sleep_guard.enforce(sleep_us);
            scrubber.scrub();

            double min_wall_ns = std::numeric_limits<double>::infinity();
            bool run_failed = false;

            {
                ProfilerScope scope(active_pipe);
                for (int epoch = 0; epoch < num_epochs; ++epoch) {
                    if (inner_iters == 1 && epoch > 0) {
                        scrubber.scrub();
                    }
                    const auto t0 = std::chrono::steady_clock::now();
                    for (int it = 0; it < inner_iters; ++it) {
                        active_pipe.realize(&ctx, output_realization, run_target);
                        if (ctx.had_error.load(std::memory_order_acquire) ||
                            ctx.out_of_memory.load(std::memory_order_relaxed)) {
                            run_failed = true;
                            break;
                        }
                    }
                    if (!run_failed && !sync_output_buffers(io.output_buffers, ctx)) {
                        run_failed = true;
                    }
                    const auto t1 = std::chrono::steady_clock::now();
                    if (run_failed) {
                        break;
                    }
                    const double epoch_ns =
                        std::chrono::duration<double, std::nano>(t1 - t0).count() /
                        static_cast<double>(inner_iters);
                    min_wall_ns = std::min(min_wall_ns, epoch_ns);
                }

                if (!run_failed) {
                    const halide_profiler_pipeline_stats *pstats = scope.pipeline_stats();
                    extract_profiler_stats(pstats, &result);
                }
            }

            if (run_failed) {
                return finalize_failure();
            }

            result.memory_peak_bytes = std::max(
                result.memory_peak_bytes, ctx.peak_bytes.load(std::memory_order_relaxed));
            result.wall_time_ns = std::isfinite(min_wall_ns) ? min_wall_ns : result.profiled_total_ns;
            if (result.profiled_total_ns <= 0.0) {
                result.profiled_total_ns = result.wall_time_ns;
            }
            result.succeeded = true;
            return result;
        } else {
            // Mode 2: Pure un-profiled wall-clock timing (preserving GPU async kernel overlap).
            const int pre_calls = std::max(1, num_warmups);
            double t1_sec = 0.0;
            for (int w = 0; w < pre_calls; ++w) {
                const auto w0 = std::chrono::steady_clock::now();
                active_pipe.realize(&ctx, output_realization, run_target);
                if (ctx.had_error.load(std::memory_order_acquire) ||
                    ctx.out_of_memory.load(std::memory_order_relaxed) ||
                    !sync_output_buffers(io.output_buffers, ctx)) {
                    return finalize_failure();
                }
                const auto w1 = std::chrono::steady_clock::now();
                t1_sec = std::chrono::duration<double>(w1 - w0).count();
            }

            const double per_epoch_wall_sec = std::max(0.004, 0.015 / static_cast<double>(num_epochs));
            int inner_iters = 1;
            if (t1_sec < per_epoch_wall_sec) {
                const double raw = std::ceil(per_epoch_wall_sec / std::max(t1_sec, 1e-6));
                inner_iters = static_cast<int>(std::clamp(raw, 1.0, 100.0));
            }

            double min_wall_ns = std::numeric_limits<double>::infinity();
            for (int epoch = 0; epoch < num_epochs; ++epoch) {
                scrubber.scrub();
                const auto t0 = std::chrono::steady_clock::now();
                for (int it = 0; it < inner_iters; ++it) {
                    active_pipe.realize(&ctx, output_realization, run_target);
                    if (ctx.had_error.load(std::memory_order_acquire) ||
                        ctx.out_of_memory.load(std::memory_order_relaxed)) {
                        return finalize_failure();
                    }
                }
                if (!sync_output_buffers(io.output_buffers, ctx)) {
                    return finalize_failure();
                }
                const auto t1 = std::chrono::steady_clock::now();
                const double epoch_ns =
                    std::chrono::duration<double, std::nano>(t1 - t0).count() /
                    static_cast<double>(inner_iters);
                min_wall_ns = std::min(min_wall_ns, epoch_ns);
            }

            result.wall_time_ns = std::isfinite(min_wall_ns) ? min_wall_ns : 0.0;
            result.memory_peak_bytes = ctx.peak_bytes.load(std::memory_order_relaxed);
            result.succeeded = true;
            return result;
        }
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
// Top-level candidate evaluation dispatcher (RemoteHook / Worker / InProcess)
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
        unsupported.succeeded = false;
        unsupported.error_message = std::move(jit_reason);
        return unsupported;
    }

    static std::atomic<bool> serialization_supported{true};
    static std::once_flag fallback_log_once;

    if (serialization_supported.load(std::memory_order_relaxed)) {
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
                io_err.succeeded = false;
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
    }

    return evaluate_candidate_in_process(
        pipeline, candidate, dag, target, hw, options, collect_profile_counters, isolated_subgraph_id);
}

namespace {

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
    std::string base = serialize_worker_request(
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
        size_t b = text.find(kBeginPrefix, pos);
        if (b == std::string::npos) {
            break;
        }
        size_t line_end = text.find('\n', b);
        if (line_end == std::string::npos) {
            break;
        }
        std::string header = text.substr(b + std::strlen(kBeginPrefix),
                                         line_end - (b + std::strlen(kBeginPrefix)));
        size_t eq_end = header.find("===");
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
        size_t e = text.find(kEndMarker, line_end + 1);
        if (e == std::string::npos) {
            break;
        }
        std::string block = text.substr(line_end + 1, e - (line_end + 1));
        if (rel_idx >= 0 && (start_idx + static_cast<size_t>(rel_idx)) < total_count) {
            const size_t global_idx = start_idx + static_cast<size_t>(rel_idx);
            out_results[global_idx] = CandidateRunResult::deserialize_text(block);
            completed_mask[global_idx] = true;
        }
        pos = e + std::strlen(kEndMarker);
    }
}

}  // namespace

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

    BudgetTimer batch_timer(std::max(0.5, total_timeout_sec));

    auto run_inproc_fallback = [&](size_t from_idx) {
        ScopedParameterBindings shared_guard(pipeline);
        for (size_t i = from_idx; i < candidates.size(); ++i) {
            if (batch_timer.expired(0.15)) {
                results[i].succeeded = false;
                results[i].timed_out = true;
                results[i].error_message = "Batch budget expired";
                continue;
            }
            results[i] = evaluate_candidate_in_process(
                pipeline, candidates[i], dag, target, hw, options,
                collect_profile_counters, isolated_subgraph_id,
                /*reuse_bound_inputs=*/(isolated_subgraph_id < 0));
            if (!results[i].succeeded &&
                (contains_case_insensitive(results[i].error_message, "beyond the min") ||
                 contains_case_insensitive(results[i].error_message, "beyond the max")) &&
                isolated_subgraph_id < 0) {
                // Candidate ShiftInwards/halo needed wider input bounds; re-infer cleanly.
                shared_guard.restore();
                shared_guard = ScopedParameterBindings(pipeline);
                results[i] = evaluate_candidate_in_process(
                    pipeline, candidates[i], dag, target, hw, options,
                    collect_profile_counters, isolated_subgraph_id,
                    /*reuse_bound_inputs=*/true);
            }
        }
    };

    if (!options.exec_hook.empty()) {
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (batch_timer.expired(0.2)) {
                results[i].timed_out = true;
                results[i].error_message = "Batch budget expired";
                continue;
            }
            results[i] = evaluate_candidate_via_remote_hook(
                pipeline, candidates[i], dag, target, hw, options,
                collect_profile_counters, batch_timer.remaining_sec());
        }
        return results;
    }

    if (options.sandbox_mode == SandboxMode::InProcess) {
        run_inproc_fallback(0);
        return results;
    }

    std::string jit_reason;
    if (!can_host_jit_execute(target, &jit_reason)) {
        for (auto &r : results) {
            r.succeeded = false;
            r.error_message = jit_reason;
        }
        return results;
    }

    const std::string worker_bin = locate_worker_executable(options);
    if (worker_bin.empty()) {
        run_inproc_fallback(0);
        return results;
    }

    try {
        ScopedTempFile hlpipe_file("pgas_bpipe_", ".hlpipe");
        std::map<std::string, Parameter> ext_params;
        Halide::serialize_pipeline(pipeline, hlpipe_file.path, ext_params);

        std::vector<bool> completed(candidates.size(), false);
        size_t start_idx = 0;

        while (start_idx < candidates.size() && !batch_timer.expired(1.2)) {
            ScopedTempFile req_file("pgas_breq_", ".txt");
            ScopedTempFile res_file("pgas_bres_", ".txt");

            const double rem_sec = batch_timer.remaining_sec();
            const double soft_deadline = std::max(0.5, rem_sec - 0.4);
            const std::string req_text = serialize_worker_batch_request(
                target, hw, options, collect_profile_counters, isolated_subgraph_id,
                soft_deadline, candidates, start_idx, ext_params);

            if (!try_write_text_file(req_file.path, req_text)) {
                run_inproc_fallback(start_idx);
                return results;
            }

            CandidateRunResult proc_status = spawn_worker_process(
                worker_bin, hlpipe_file.path, req_file.path, res_file.path,
                options.memory_limit_bytes, rem_sec + 1.5);

            parse_batch_results_file(res_file.path, start_idx, candidates.size(), results, completed);

            size_t next_uncompleted = start_idx;
            while (next_uncompleted < candidates.size() && completed[next_uncompleted]) {
                ++next_uncompleted;
            }
            if (next_uncompleted >= candidates.size()) {
                break;
            }

            // Mark the candidate that was in flight when the worker exited/timed out.
            results[next_uncompleted].succeeded = false;
            results[next_uncompleted].timed_out = proc_status.timed_out;
            results[next_uncompleted].out_of_memory = proc_status.out_of_memory;
            results[next_uncompleted].error_message =
                proc_status.error_message.empty() ?
                    "Worker exited before completing candidate" :
                    proc_status.error_message;
            completed[next_uncompleted] = true;

            if (proc_status.timed_out) {
                for (size_t j = next_uncompleted + 1; j < candidates.size(); ++j) {
                    results[j].succeeded = false;
                    results[j].timed_out = true;
                    results[j].error_message = "Batch budget expired";
                }
                break;
            }
            start_idx = next_uncompleted + 1;
        }

        for (size_t j = 0; j < candidates.size(); ++j) {
            if (!completed[j] && results[j].error_message.empty()) {
                results[j].succeeded = false;
                results[j].timed_out = true;
                results[j].error_message = "Batch budget expired";
            }
        }
        return results;
    } catch (...) {
        run_inproc_fallback(0);
        return results;
    }
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
