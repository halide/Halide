#include "HalideRuntime.h"
#include "printer.h"
#include "runtime_atomics.h"
#include "scoped_mutex_lock.h"

// Note: The profiler thread may out-live any valid user_context, or
// be used across many different user_contexts, so nothing it calls
// can depend on the user context.

extern "C" {
// Returns the address of the global halide_profiler state
WEAK halide_profiler_state *halide_profiler_get_state() {
    static halide_profiler_state s = {
        {{0}},    // The mutex
        nullptr,  // pipeline stats
        nullptr,  // sampling thread
        nullptr,  // running instances
        nullptr,  // get_remote_profiler_state callback
        1000,     // Sampling rate in us
        0         // Flag that tells us to shutdown when it turns to 1
    };

    return &s;
}

#if TIMER_PROFILING
extern "C" void halide_start_timer_chain();
extern "C" void halide_disable_timer_interrupt();
extern "C" void halide_enable_timer_interrupt();
#endif

WEAK void halide_profiler_lock(struct halide_profiler_state *state) {
#if TIMER_PROFILING
    halide_disable_timer_interrupt();
#endif
    halide_mutex_lock(&state->lock);
}

WEAK void halide_profiler_unlock(struct halide_profiler_state *state) {
#if TIMER_PROFILING
    halide_enable_timer_interrupt();
#endif
    halide_mutex_unlock(&state->lock);
}
}

namespace Halide {
namespace Runtime {

namespace Internal {

class LockProfiler {
    halide_profiler_state *state;

public:
    explicit LockProfiler(halide_profiler_state *s)
        : state(s) {
        halide_profiler_lock(s);
    }
    ~LockProfiler() {
        halide_profiler_unlock(state);
    }
};

WEAK halide_profiler_pipeline_stats *find_or_create_pipeline(const char *pipeline_name,
                                                             int num_funcs,
                                                             const char *const *func_names,
                                                             const char *const *func_ir_names,
                                                             const int *func_parents,
                                                             const int *func_canonical_ids,
                                                             const int *func_kinds,
                                                             const int *func_buffer_func_ids,
                                                             const uint32_t *func_counters_approximated) {
    halide_profiler_state *s = halide_profiler_get_state();

    for (halide_profiler_pipeline_stats *p = s->pipelines; p;
         p = (halide_profiler_pipeline_stats *)(p->next)) {
        // The same pipeline will deliver the same global constant
        // string, so they can be compared by pointer.
        if (p->name == pipeline_name &&
            p->num_funcs == num_funcs) {
            return p;
        }
    }
    // Create a new pipeline stats entry.
    halide_profiler_pipeline_stats *p =
        (halide_profiler_pipeline_stats *)malloc(sizeof(halide_profiler_pipeline_stats));
    if (!p) {
        return nullptr;
    }
    __builtin_memset(p, 0, sizeof(halide_profiler_pipeline_stats));
    p->next = s->pipelines;
    p->name = pipeline_name;
    p->num_funcs = num_funcs;
    size_t func_stats_storage = num_funcs * sizeof(halide_profiler_func_stats);
    p->funcs = (halide_profiler_func_stats *)malloc(func_stats_storage);
    if (!p->funcs) {
        free(p);
        return nullptr;
    }
    __builtin_memset(p->funcs, 0, func_stats_storage);
    for (int i = 0; i < num_funcs; i++) {
        p->funcs[i].name = func_names[i];
        p->funcs[i].ir_name = func_ir_names[i];
        p->funcs[i].parent = func_parents[i];
        p->funcs[i].canonical_id = func_canonical_ids[i];
        p->funcs[i].kind = (halide_profiler_func_kind)func_kinds[i];
        p->funcs[i].buffer_func_id = func_buffer_func_ids[i];
        p->funcs[i].counters_approximated = func_counters_approximated[i];
    }
    s->pipelines = p;
    return p;
}

WEAK void update_running_instance(halide_profiler_instance_state *instance, uint64_t time) {
    halide_profiler_func_stats *f = instance->funcs + instance->current_func;
    f->time += time;
    f->active_threads_numerator += instance->active_threads;
    f->active_threads_denominator += 1;
    instance->samples++;
    instance->active_threads_numerator += instance->active_threads;
    instance->active_threads_denominator += 1;
    instance->billed_time += time;
}

extern "C" WEAK int halide_profiler_sample(struct halide_profiler_state *s, uint64_t *prev_t) {
    if (!s->instances) {
        // No Halide code is currently running
        return 0;
    }
    halide_profiler_instance_state *instance = s->instances;

    if (s->get_remote_profiler_state) {
        // Execution has disappeared into remote code running
        // on an accelerator (e.g. Hexagon DSP)

        // It shouldn't be possible to get into a state where multiple
        // pipelines are being profiled and one or both of them uses
        // get_remote_profiler_state.
        halide_debug_assert(nullptr, s->instances->next == nullptr);

        s->get_remote_profiler_state(&(instance->current_func), &(instance->active_threads));
    }

    uint64_t t_now = halide_current_time_ns(nullptr);
    uint64_t dt = t_now - *prev_t;
    while (instance) {
        update_running_instance(instance, dt);
        instance = instance->next;
    }
    *prev_t = t_now;
    return 0;
}

WEAK void sampling_profiler_thread(void *) {
    halide_profiler_state *s = halide_profiler_get_state();

    // grab the lock
    halide_mutex_lock(&s->lock);

    uint64_t t1 = halide_current_time_ns(nullptr);
    uint64_t t = t1;
    while (!s->shutdown || s->instances) {
        int err = halide_profiler_sample(s, &t);
        if (err < 0) {
            break;
        }
        // Release the lock, sleep, reacquire.
        halide_mutex_unlock(&s->lock);
        halide_sleep_us(nullptr, s->sleep_time);
        halide_mutex_lock(&s->lock);
    }

    halide_mutex_unlock(&s->lock);
}

// Word-wrap `str` to `max_cols` columns; every line after the first is
// preceded by `indent` spaces.
WEAK void print_wrapped(void *user_context, int indent, int max_cols, const char *str) {
    const char *start = str;
    char *line_buf = (char *)__builtin_alloca(max_cols + 2);
    int spaces = 0;
    while (true) {
        for (int i = 0; i < spaces; i++) {
            line_buf[i] = ' ';
        }
        int line_end = 0;
        for (int j = 0; j < max_cols - spaces; j++) {
            line_buf[spaces + j] = start[j];
            if (start[j] == '\0') {
                halide_print(user_context, line_buf);
                return;
            }
            if (start[j] == ' ') {
                line_end = spaces + j;
            }
        }
        if (line_end == 0) {
            line_end = max_cols;
        }
        line_buf[line_end] = '\n';
        line_buf[line_end + 1] = '\0';
        halide_print(user_context, line_buf);
        start += line_end - spaces + 1;
        spaces = indent;
    }
}

// Set by halide_profiler_set_json_output. Guarded by the profiler lock.
WEAK char *profiler_json_output = nullptr;

}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

namespace {

template<typename T>
void sync_compare_max_and_swap(T *ptr, T val) {
    using namespace Halide::Runtime::Internal::Synchronization;

    T old_val = *ptr;
    while (val > old_val) {
        if (atomic_cas_strong_sequentially_consistent(ptr, &old_val, &val)) {
            return;
        }
    }
}

}  // namespace

extern "C" {
// Returns the address of the pipeline state associated with pipeline_name.
WEAK halide_profiler_pipeline_stats *halide_profiler_get_pipeline_state(const char *pipeline_name) {
    halide_profiler_state *s = halide_profiler_get_state();

    LockProfiler lock(s);

    for (halide_profiler_pipeline_stats *p = s->pipelines; p;
         p = (halide_profiler_pipeline_stats *)(p->next)) {
        // The same pipeline will deliver the same global constant
        // string, so they can be compared by pointer.
        if (p->name == pipeline_name) {
            return p;
        }
    }
    return nullptr;
}

// Populates the instance state struct
WEAK int halide_profiler_instance_start(void *user_context,
                                        const char *pipeline_name,
                                        int num_funcs,
                                        const char *const *func_names,
                                        const char *const *func_ir_names,
                                        const int *func_parents,
                                        const int *func_canonical_ids,
                                        const int *func_kinds,
                                        const int *func_buffer_func_ids,
                                        const uint32_t *func_counters_approximated,
                                        uint64_t native_vector_bytes,
                                        halide_profiler_instance_state *instance) {
    // Tell the instance where we stashed the per-func state - just after the
    // instance itself.

    // First check that the layout agrees with the amount of stack space
    // allocated in the pipeline
    static_assert((sizeof(halide_profiler_func_stats) & 7) == 0);
    halide_profiler_func_stats *funcs = (halide_profiler_func_stats *)(instance + 1);

    // Zero initialize the instance and func state
    __builtin_memset(instance, 0, (uint8_t *)(funcs + num_funcs) - (uint8_t *)instance);

    instance->funcs = funcs;

    halide_profiler_state *s = halide_profiler_get_state();
    {
        LockProfiler lock(s);

        // Push this instance onto the running instances list
        if (s->instances) {
            s->instances->prev_next = &(instance->next);

            // If there was something already running using the remote polling
            // method, we can't profile something else at the same time.
            if (s->get_remote_profiler_state) {
                error(user_context) << "Cannot profile pipeline " << pipeline_name
                                    << " while pipeline " << s->instances->pipeline_stats->name
                                    << " is running, because it is running on a device.";
                return halide_error_code_cannot_profile_pipeline;
            }
        }
        instance->next = s->instances;
        instance->prev_next = &(s->instances);
        s->instances = instance;

        // Find or create the pipeline statistics for this pipeline.
        halide_profiler_pipeline_stats *p =
            find_or_create_pipeline(pipeline_name, num_funcs,
                                    func_names, func_ir_names, func_parents, func_canonical_ids,
                                    func_kinds, func_buffer_func_ids,
                                    func_counters_approximated);
        if (!p) {
            // Allocating space to track the statistics failed.
            return halide_error_out_of_memory(user_context);
        }
        p->native_vector_bytes = native_vector_bytes;

        // Tell the instance the pipeline to which it belongs.
        instance->pipeline_stats = p;

        if (!s->sampling_thread) {
#if TIMER_PROFILING
            halide_start_clock(user_context);
            halide_start_timer_chain();
            s->sampling_thread = (halide_thread *)1;
#else
            halide_start_clock(user_context);
            s->sampling_thread = halide_spawn_thread(sampling_profiler_thread, nullptr);
#endif
        }
    }

    instance->start_time = halide_current_time_ns(user_context);

    return 0;
}

WEAK int halide_profiler_instance_end(void *user_context, halide_profiler_instance_state *instance) {
    uint64_t end_time = halide_current_time_ns(user_context);
    halide_profiler_state *s = halide_profiler_get_state();
    LockProfiler lock(s);

    if (instance->should_collect_statistics) {

        uint64_t true_duration = end_time - instance->start_time;
        halide_profiler_pipeline_stats *p = instance->pipeline_stats;

        // Retire the instance, accumulating statistics onto the statistics
        // for this pipeline. Memory and per-Func counter fields accumulate
        // regardless of whether the run produced samples — those counters
        // were updated by the Halide code itself, not by the sampler, so
        // they're valid even for unsampled runs.
        p->active_threads_numerator += instance->active_threads_numerator;
        p->active_threads_denominator += instance->active_threads_denominator;
        p->memory_total += instance->memory_total;
        p->memory_peak = max(p->memory_peak, instance->memory_peak);
        p->num_allocs += instance->num_allocs;
        p->runs++;
        p->samples += instance->samples;

        // Per-Func *counter* fields accumulate every run. Per-Func *time*
        // fields only get a meaningful contribution from runs that the
        // sampler actually hit (billed_time > 0): the time-accounting math
        // in this function relies on a non-zero billed_time, and a run
        // that completes between two sampler ticks has nothing useful to
        // contribute. Including such runs in p->time would make the sum
        // of fs->time across Funcs less than p->time, breaking percentage
        // math in the report.

        // First, the per-Func counter fields. Their layout: stack_peak is
        // a per-instance "max" field; everything after it is a uint64_t
        // counter we sum across instances.
        for (int f = 0; f < p->num_funcs; f++) {
            halide_profiler_func_stats *func = p->funcs + f;
            const halide_profiler_func_stats *instance_func = instance->funcs + f;
            func->memory_peak = max(func->memory_peak, instance_func->memory_peak);
            func->stack_peak = max(func->stack_peak, instance_func->stack_peak);
            uint64_t *counter = (&func->stack_peak) + 1;
            uint64_t *end = (uint64_t *)(func + 1);
            const uint64_t *instance = (&instance_func->stack_peak) + 1;
            while (counter != end) {
                *counter++ += *instance++;
            }
        }

        // Then per-Func time, only for runs the sampler reached. Compute
        // an adjustment factor to account for the fact that the billed
        // time is not exactly the duration between start and end calls.
        // We could avoid this by force-sampling at the start and end of
        // the pipeline, but that would overcount whatever the last value
        // of current_func happens to be at the end, and undercount time
        // spent in the first Func. Sampling events need to happen
        // independently (in the random-variable sense) of any changes to
        // current_func.
        if (instance->billed_time > 0) {
            p->time += true_duration;
            p->billed_runs++;
            double adjustment = (double)true_duration / instance->billed_time;
            for (int f = 0; f < p->num_funcs; f++) {
                halide_profiler_func_stats *func = p->funcs + f;
                const halide_profiler_func_stats *instance_func = instance->funcs + f;
                // clang-tidy wants me to use a c standard library function
                // to do the rounding below, but those aren't guaranteed to
                // be available when compiling the runtime.
                func->time += (uint64_t)(instance_func->time * adjustment + 0.5);  // NOLINT
            }
        }
    }

    // Remove myself from the doubly-linked list
    *(instance->prev_next) = instance->next;
    if (instance->next) {
        instance->next->prev_next = instance->prev_next;
    }
    return 0;
}

WEAK void halide_profiler_stack_peak_update(void *user_context,
                                            halide_profiler_instance_state *instance,
                                            uint64_t *f_values) {
    // Note: Update to the counter is done without grabbing the state's lock to
    // reduce lock contention. One potential issue is that other call that frees the
    // pipeline and function stats structs may be running in parallel. However, the
    // current destructor (called on profiler shutdown) does not free the structs
    // unless user specifically calls halide_profiler_reset().

    // Update per-func memory stats
    for (int i = 0; i < instance->pipeline_stats->num_funcs; ++i) {
        if (f_values[i] != 0) {
            sync_compare_max_and_swap(&(instance->funcs[i]).stack_peak, f_values[i]);
        }
    }
}

WEAK void halide_profiler_memory_allocate(void *user_context,
                                          halide_profiler_instance_state *instance,
                                          int func_id,
                                          uint64_t incr) {
    using namespace Halide::Runtime::Internal::Synchronization;

    // It's possible to have 'incr' equal to zero if the allocation is not
    // executed conditionally.
    if (incr == 0) {
        return;
    }

    halide_abort_if_false(user_context, instance != nullptr);
    halide_abort_if_false(user_context, func_id >= 0);
    halide_abort_if_false(user_context, func_id < instance->pipeline_stats->num_funcs);

    halide_profiler_func_stats *func = &instance->funcs[func_id];

    // Note: Update to the counter is done without grabbing the state's lock to
    // reduce lock contention. One potential issue is that another call that
    // frees the pipeline and function stats structs may be running in
    // parallel. However, the current destructor (called on profiler shutdown)
    // does not free the structs unless user specifically calls
    // halide_profiler_reset().

    // num_allocs and memory_total go through halide_profiler_update_counters.
    uint64_t p_mem_current = atomic_add_fetch_sequentially_consistent(&instance->memory_current, incr);
    sync_compare_max_and_swap(&instance->memory_peak, p_mem_current);

    uint64_t f_mem_current = atomic_add_fetch_sequentially_consistent(&func->memory_current, incr);
    sync_compare_max_and_swap(&func->memory_peak, f_mem_current);
}

WEAK void halide_profiler_memory_free(void *user_context,
                                      halide_profiler_instance_state *instance,
                                      int func_id,
                                      uint64_t decr) {
    using namespace Halide::Runtime::Internal::Synchronization;

    // It's possible to have 'decr' equal to zero if the allocation is not
    // executed conditionally.
    if (decr == 0) {
        return;
    }

    halide_abort_if_false(user_context, instance != nullptr);
    halide_abort_if_false(user_context, func_id >= 0);
    halide_abort_if_false(user_context, func_id < instance->pipeline_stats->num_funcs);

    halide_profiler_func_stats *func = &instance->funcs[func_id];

    // Note: Update to the counter is done without grabbing the state's lock to
    // reduce lock contention. One potential issue is that other call that frees the
    // pipeline and function stats structs may be running in parallel. However, the
    // current destructor (called on profiler shutdown) does not free the structs
    // unless user specifically calls halide_profiler_reset().

    // Update per-pipeline memory stats
    atomic_sub_fetch_sequentially_consistent(&instance->memory_current, decr);

    // Update per-func memory stats
    atomic_sub_fetch_sequentially_consistent(&func->memory_current, decr);
}

// Bit positions in halide_profiler_func_stats::counters_approximated. Must
// stay in sync with the counter enum in src/Profiling.cpp.
enum {
    counter_memory_total = 0,
    counter_num_allocs = 1,
    counter_parallel_loops = 2,
    counter_parallel_tasks = 3,
    counter_points_required_at_root = 4,
    counter_points_computed = 5,
    counter_scalar_loads = 6,
    counter_vector_loads = 7,
    counter_gathers = 8,
    counter_bytes_loaded = 9,
    counter_scalar_stores = 10,
    counter_vector_stores = 11,
    counter_scatters = 12,
    counter_bytes_stored = 13,
    counter_realizations = 14,
    counter_productions = 15,
    counter_points_required_at_realization = 16,
    counter_points_required_at_production = 17,
    counter_points_required_inwards = 18,
    counter_productions_if_inwards = 19,
};

ALWAYS_INLINE bool counter_is_approximate(const halide_profiler_func_stats *fs, int counter) {
    return (fs->counters_approximated & (1u << counter)) != 0;
}

// Append msg to a JSON string-array builder as an escaped "..." element,
// preceded by a comma unless it's the first. Returns false without appending
// if it wouldn't fit, so the array stays bounded and is never left truncated
// mid-string. (extern "C++" because this file is inside an extern "C" block
// and templates need C++ linkage.)
extern "C++" {
template<uint64_t N>
ALWAYS_INLINE bool json_append_escaped(StringStreamPrinter<N> &out, bool &first,
                                       const char *msg) {
    if (out.size() + 2 * strlen(msg) + 8 >= out.capacity()) {
        return false;
    }
    out << (first ? "\"" : ", \"");
    first = false;
    char one[2] = {0, 0};
    for (const char *c = msg; *c; c++) {
        if (*c == '"' || *c == '\\') {
            out << "\\";
        }
        one[0] = *c;
        out << one;
    }
    out << "\"";
    return true;
}
}  // extern "C++"

WEAK void halide_profiler_report_unlocked(void *user_context, halide_profiler_state *s) {
    StringStreamPrinter<1024> sstr(user_context);

    // When JSON output is requested, we render each pipeline's warnings into
    // a "[...]" array string here (in pipeline-list order) as we print the
    // report below, and emit them in the JSON pass. Null means no warnings.
    const char *json_path = profiler_json_output ? profiler_json_output : getenv("HL_PROFILER_JSON_OUTPUT");
    int num_pipelines = 0;
    for (halide_profiler_pipeline_stats *p = s->pipelines; p;
         p = (halide_profiler_pipeline_stats *)(p->next)) {
        num_pipelines++;
    }
    // Pipeline-level warnings, one JSON array string per pipeline.
    char **pipeline_warnings = nullptr;
    // Per-Func warnings, grouped by canonical id: for each pipeline, an array
    // (indexed by canonical id) of JSON array strings, nested into each Func's
    // JSON entry below.
    char ***pipeline_func_warnings = nullptr;
    // Per-pipeline subtree-cumulative func stats, computed once while printing
    // the report (which needs them anyway) and consumed by the JSON pass.
    halide_profiler_func_stats **pipeline_cumulative = nullptr;
    if (json_path && num_pipelines) {
        // These allocations are small; if they fail the system is in a bad
        // enough state that bailing out immediately beats trying to limp along.
        pipeline_warnings = (char **)malloc(num_pipelines * sizeof(char *));
        halide_abort_if_false(user_context, pipeline_warnings != nullptr);
        __builtin_memset(pipeline_warnings, 0, num_pipelines * sizeof(char *));
        pipeline_func_warnings = (char ***)malloc(num_pipelines * sizeof(char **));
        halide_abort_if_false(user_context, pipeline_func_warnings != nullptr);
        __builtin_memset(pipeline_func_warnings, 0, num_pipelines * sizeof(char **));
        pipeline_cumulative = (halide_profiler_func_stats **)malloc(
            num_pipelines * sizeof(halide_profiler_func_stats *));
        halide_abort_if_false(user_context, pipeline_cumulative != nullptr);
        __builtin_memset(pipeline_cumulative, 0,
                         num_pipelines * sizeof(halide_profiler_func_stats *));
    }

    // Decide whether to emit ANSI color escapes. HL_COLORS, if set, is an
    // explicit override matching IRPrinter: "0" forces colors off, anything
    // else on. Otherwise honor NO_COLOR and auto-detect a color-capable
    // terminal. Checking TERM alone isn't enough: CI and other redirected
    // environments often set TERM=xterm-256color while stdout is a pipe or
    // file, which would splatter escape codes into the captured log. The
    // report is printed via halide_print, whose default writes to stdout.
    bool support_colors;
    const char *hl_colors = getenv("HL_COLORS");
    if (hl_colors) {
        support_colors = atoi(hl_colors) != 0;
    } else {
        const char *no_color = getenv("NO_COLOR");
        const char *term = getenv("TERM");
        support_colors =
            !(no_color && no_color[0]) &&
            term && (strstr(term, "color") || strstr(term, "xterm")) &&
            isatty(STDOUT_FILENO);
    }

    // Column-aligned rows are produced from `const char *` templates. A
    // run of an uppercase marker char is a slot — the marker picks the
    // formatter (see apply_template's switch below), and the run length
    // is the slot width. Anything else is literal. To widen a column,
    // type more of the marker.

    auto pad_bytes_to = [&](uint64_t target, char pad_char = ' ') {
        char buf[2] = {pad_char, 0};
        while (sstr.size() < target) {
            sstr << buf;
        }
    };

    auto truncate_bytes_to = [&](uint64_t target) {
        if (sstr.size() > target) {
            sstr.erase(sstr.size() - target);
        }
    };

    auto emit_literal_run = [&](char c, int n) {
        char buf[2] = {c, 0};
        for (int i = 0; i < n; i++) {
            sstr << buf;
        }
    };

    // Emit `text` with the SGR "faint" attribute when the terminal supports
    // it, otherwise plain. Faint composes with whatever foreground color is
    // active (so it works correctly inside the dim-italic section header
    // too). Returns the number of ANSI bytes emitted -- bytes that don't
    // count toward visible column width, so callers add it to their pad
    // target to keep columns aligned.
    auto emit_dim = [&](const char *text) -> uint64_t {
        if (support_colors) {
            uint64_t before = sstr.size();
            sstr << "\033[2m" << text << "\033[22m";
            return sstr.size() - before - strlen(text);
        }
        sstr << text;
        return 0;
    };

    // Each emit_* below fills exactly `width` visible bytes.

    // (emit_name lives inside the per-pipeline loop below; it needs access
    // to the pipeline's tree structure to draw the indent.)

    auto emit_time = [&](uint64_t time_ns, uint32_t runs, int width) {
        uint64_t target = sstr.size() + width;
        float val = time_ns / (runs * 1000000.0f);
        // Switch from ms to s above 1 s so values fit a tighter column.
        const char *unit = "ms";
        if (val >= 1000) {
            val /= 1000.0f;
            unit = "s ";
        }
        if (val < 1000) {
            sstr << " ";
        }
        if (val < 100) {
            sstr << " ";
        }
        if (val < 10) {
            sstr << " ";
        }
        sstr << val;
        sstr.erase(4);  // halide_double_to_string emits 6 decimals; trim to 2.
        target += emit_dim(unit);
        pad_bytes_to(target);
    };

    auto emit_percentage = [&](uint64_t numerator, uint64_t denom, int width) {
        uint64_t target = sstr.size() + width;
        int perthousand = 0;
        if (denom != 0) {
            perthousand = (1000 * numerator) / denom;
        }
        sstr << "(";
        if (perthousand < 100) {
            sstr << " ";
        }
        int percent = perthousand / 10;
        sstr << percent << "." << (perthousand - percent * 10) << "%)";
        pad_bytes_to(target);
    };

    // SI-suffixed integer with no padding, for free-form summary text.
    // Matches emit_counter's scaling but emits no leading or trailing padding
    // and shows zero as "0" rather than blank.
    auto emit_si = [&](uint64_t x) {
        const char *suffixes[] = {"", "K", "M", "G", "T", "P", "E"};
        int scale = 0;
        while (x >= 10000) {
            scale++;
            x = (x + 499) / 1000;
        }
        sstr << x;
        if (scale > 0) {
            emit_dim(suffixes[scale]);
        }
    };

    // SI-suffixed counter (10000 -> 10K, 1e6 -> 1.0M, ...). Zero is blank.
    // When `approx`, the value is a conservative upper bound and gets a '<'
    // immediately to its left (consuming one leading pad space).
    auto emit_counter = [&](uint64_t x, int width, bool approx = false) {
        uint64_t target = sstr.size() + width;
        if (x) {
            const char *suffixes[] = {" ", "K", "M", "G", "T", "P", "E"};
            for (int i = 6; i < width; i++) {
                sstr << " ";
            }
            int scale = 0;
            while (x >= 10000) {
                scale++;
                x = (x + 499) / 1000;
            }
            bool reserved = approx;
            for (uint64_t y = x; y < 10000; y *= 10) {
                if (reserved) {
                    reserved = false;  // leave room for the '<'
                } else {
                    sstr << " ";
                }
            }
            if (approx) {
                sstr << "<";
            }
            sstr << x;
            target += emit_dim(suffixes[scale]);
        }
        pad_bytes_to(target);
    };

    // Positive float, up to two decimal places. Falls back to emit_counter
    // for values that don't fit.
    auto emit_float = [&](float x, int width, bool approx = false) {
        if (x >= 10000) {
            emit_counter((uint64_t)x, width, approx);
            return;
        }
        uint64_t target = sstr.size() + width;
        int left_pad = width - 7;
        left_pad += x < 10;
        left_pad += x < 100;
        left_pad += x < 1000;
        pad_bytes_to(sstr.size() + left_pad - (approx ? 1 : 0));
        if (approx) {
            sstr << "<";
        }
        sstr << x;
        pad_bytes_to(target);
        truncate_bytes_to(target);
    };

    // A counter accumulated over `runs` runs. Renders the per-run value if
    // constant per run, otherwise the average. Zero is blank.
    auto emit_normalized_counter = [&](uint64_t x, uint32_t runs, int width, bool approx = false) {
        if (x % runs == 0) {
            emit_counter(x / runs, width, approx);
        } else {
            emit_float((float)x / runs, width, approx);
        }
    };

    // Walk `tmpl`, calling `resolve(c, n)` for each maximal run of
    // identical chars. The resolver decides what to emit.
    auto apply_template = [&](const char *tmpl, auto resolve) {
        while (*tmpl) {
            char c = *tmpl;
            int n = 0;
            while (tmpl[n] == c) {
                n++;
            }
            resolve(c, n);
            tmpl += n;
        }
    };

    constexpr const char *horiz_rule =
        "--------------------------------------------------------------------------------------------------------\n";
    constexpr const char *func_row =
        "NNNNNNNNNNNNNNNNNNNNNNNNN|TTTTTTTTT PPPPPPPP|HHHHHH |LLLLLL|KKKKKK|AAAAAA|MMMMMM|VVVVVV|RRRRRRRR |YYYYY|";
    constexpr const char *allocation_func_row =
        "NNNNNNNNNNNNNNNNNNNNNNNNN|ZZZZZZZZZZZZZZZZZZ|       |      |      |AAAAAA|MMMMMM|VVVVVV|         |     |";
    constexpr const char *column_legend_row_1 =
        "  name                   | time     percent | active|  parallel   | heap | peak | avg  |recompute|notes|";
    constexpr const char *column_legend_row_2 =
        "                         |                  |threads| loops| tasks|allocs|  mem |  mem |  ratio  |     |";

    int pipeline_pos = -1;
    for (halide_profiler_pipeline_stats *p = s->pipelines; p;
         p = (halide_profiler_pipeline_stats *)(p->next)) {
        // Position in the pipeline list, matched by the JSON pass below.
        // Incremented before any `continue` so the two passes stay aligned.
        pipeline_pos++;
        if (!p->runs) {
            continue;
        }

        // Is the pipeline entirely serial?
        uint64_t total_parallel_loops = 0;
        uint64_t total_parallel_tasks = 0;
        for (int i = 0; i < p->num_funcs; i++) {
            total_parallel_loops += p->funcs[i].parallel_loops;
            total_parallel_tasks += p->funcs[i].parallel_tasks;
        }
        bool serial = total_parallel_loops == 0;

        // Pipeline summary (free-form, not column-aligned). Times are
        // averaged over billed_runs (runs that produced samples), not
        // total runs — see halide_profiler_instance_end for why.
        {
            float total_ms = p->time / 1000000.0f;
            int time_runs = p->billed_runs ? p->billed_runs : 1;
            sstr.clear();
            emit_dim(horiz_rule);
            sstr << p->name << "\n"
                 << " total time: " << total_ms << " ms"
                 << "  samples: " << p->samples
                 << "  runs: " << p->runs;
            if (p->billed_runs != p->runs) {
                sstr << " (" << p->billed_runs << " timed)";
            }
            sstr << "  time per run: " << total_ms / time_runs << " ms\n";
            if (!serial) {
                float threads = p->active_threads_numerator / (p->active_threads_denominator + 1e-10f);
                sstr << " average threads used: " << threads
                     << "  parallel loops: ";
                emit_si(total_parallel_loops / p->runs);
                sstr << "  parallel tasks: ";
                emit_si(total_parallel_tasks / p->runs);
                sstr << "\n";
            }
            sstr << " heap allocations: " << p->num_allocs
                 << "  peak heap usage: ";
            emit_si(p->memory_peak);
            sstr << "\n";
            halide_print(user_context, sstr.str());
        }

        // Decide whether to emit the per-func table at all.
        bool print_f_states = p->time || p->memory_total;
        if (!print_f_states) {
            for (int i = 0; i < p->num_funcs; i++) {
                if (p->funcs[i].stack_peak) {
                    print_f_states = true;
                    break;
                }
            }
        }
        if (!print_f_states) {
            continue;
        }

        // DFS over the compute_at tree (parent == -1 is a root). The
        // order becomes the row order; depth + is_last_sibling drive
        // the tree-art glyphs in emit_name.
        int *func_depth = (int *)__builtin_alloca(p->num_funcs * sizeof(int));
        int *tree_order = (int *)__builtin_alloca(p->num_funcs * sizeof(int));
        bool *visited = (bool *)__builtin_alloca(p->num_funcs * sizeof(bool));
        bool *is_last_sibling = (bool *)__builtin_alloca(p->num_funcs * sizeof(bool));
        __builtin_memset(visited, 0, p->num_funcs * sizeof(bool));
        int tree_count = 0;
        auto dfs = [&](auto &self, int parent_idx, int depth) -> void {
            // Emit hoist_storage allocation entries (always leaves) before
            // the producer entries at this level. In the IR a Func's
            // Allocate precedes its Produce, so this keeps the allocation
            // row ahead of the computation it feeds — which compute_with
            // otherwise inverts, since it nests one Func's production inside
            // a sibling's loop while its storage stays a sibling here.
            auto is_alloc = [&](int i) {
                return p->funcs[i].kind == halide_profiler_func_kind_allocation;
            };
            // The last emitted child (drives └ vs ├): the last producer if
            // any, else the last allocation.
            int last = -1;
            for (int i = 0; i < p->num_funcs; i++) {
                if (p->funcs[i].parent == parent_idx && !visited[i] && !is_alloc(i)) {
                    last = i;
                }
            }
            if (last == -1) {
                for (int i = 0; i < p->num_funcs; i++) {
                    if (p->funcs[i].parent == parent_idx && !visited[i]) {
                        last = i;
                    }
                }
            }
            for (int pass = 0; pass < 2; pass++) {
                for (int i = 0; i < p->num_funcs; i++) {
                    if (p->funcs[i].parent == parent_idx && !visited[i] &&
                        is_alloc(i) == (pass == 0)) {
                        visited[i] = true;
                        func_depth[i] = depth;
                        is_last_sibling[i] = (i == last);
                        tree_order[tree_count++] = i;
                        self(self, i, depth + 1);
                    }
                }
            }
        };
        dfs(dfs, -1, 0);
        // Any orphans (e.g. parent points outside the array) get appended at
        // the end at depth 0 rather than being silently dropped.
        for (int i = 0; i < p->num_funcs; i++) {
            if (!visited[i]) {
                func_depth[i] = 0;
                is_last_sibling[i] = true;
                tree_order[tree_count++] = i;
            }
        }

        // Subtree-cumulative stats: for each Func, its own counters plus those
        // of all its descendants, folded in via tree order. Every counter is
        // summed — including the memory and stack peaks, since a Func and its
        // descendants can be live at once, so summing their peaks is a
        // pessimistic bound on the subtree's peak footprint. parallel_tasks is
        // the exception: it latches downward (a Func realized inside a parent's
        // parallel loop inherits the parent's task count) to match how the
        // report attributes tasks. Held in a halide_profiler_func_stats so the
        // same values feed both the report below and the JSON output.
        constexpr size_t cum_counter_offset =
            __builtin_offsetof(halide_profiler_func_stats, memory_total);
        constexpr int cum_counter_words =
            (int)((sizeof(halide_profiler_func_stats) - cum_counter_offset) /
                  sizeof(uint64_t));
        halide_profiler_func_stats *cum_stats =
            (halide_profiler_func_stats *)__builtin_alloca(
                p->num_funcs * sizeof(halide_profiler_func_stats));
        __builtin_memset(cum_stats, 0,
                         p->num_funcs * sizeof(halide_profiler_func_stats));
        // Propagation to parents (children already folded in by tree order).
        for (int i = p->num_funcs - 1; i >= 0; i--) {
            int j = tree_order[i];
            cum_stats[j].time += p->funcs[j].time;
            cum_stats[j].memory_peak += p->funcs[j].memory_peak;
            cum_stats[j].stack_peak += p->funcs[j].stack_peak;
            uint64_t *jc = (uint64_t *)((char *)&cum_stats[j] + cum_counter_offset);
            const uint64_t *sc =
                (const uint64_t *)((const char *)&p->funcs[j] + cum_counter_offset);
            for (int w = 0; w < cum_counter_words; w++) {
                jc[w] += sc[w];
            }
            int parent = p->funcs[j].parent;
            if (parent >= 0 && parent < p->num_funcs) {
                cum_stats[parent].time += cum_stats[j].time;
                cum_stats[parent].memory_peak += cum_stats[j].memory_peak;
                cum_stats[parent].stack_peak += cum_stats[j].stack_peak;
                uint64_t *pc =
                    (uint64_t *)((char *)&cum_stats[parent] + cum_counter_offset);
                for (int w = 0; w < cum_counter_words; w++) {
                    pc[w] += jc[w];
                }
            }
        }
        // parallel_tasks is the one field that doesn't sum across a subtree.
        // The report latches it downward instead — a Func realized inside a
        // parent's parallel loop inherits the parent's task count if it has
        // none of its own — so do the same here, overwriting the summed value.
        // Both the report and the JSON cumulative stats therefore see the
        // latched value rather than a subtree sum (the JSON emitter notes this).
        for (int i = 0; i < p->num_funcs; i++) {
            cum_stats[i].parallel_tasks = 0;
        }
        for (int i = 0; i < p->num_funcs; i++) {
            int j = tree_order[i];
            int parent = p->funcs[j].parent;
            if (parent >= 0 && parent < p->num_funcs) {
                if (p->funcs[j].parallel_tasks == 0) {
                    cum_stats[j].parallel_tasks = cum_stats[parent].parallel_tasks;
                } else {
                    cum_stats[j].parallel_tasks = p->funcs[j].parallel_tasks;
                }
            }
        }
        // Persist a copy for the JSON pass, which runs after all reports print.
        if (pipeline_cumulative) {
            halide_profiler_func_stats *copy =
                (halide_profiler_func_stats *)malloc(
                    p->num_funcs * sizeof(halide_profiler_func_stats));
            halide_abort_if_false(user_context, copy != nullptr);
            memcpy(copy, cum_stats,
                   p->num_funcs * sizeof(halide_profiler_func_stats));
            pipeline_cumulative[pipeline_pos] = copy;
        }

        // Rows to print, in tree-DFS order, skipping bookkeeping slots
        // that would be noise (no time, no allocs).
        int f_stats_count = 0;
        const halide_profiler_func_stats **f_stats =
            (const halide_profiler_func_stats **)__builtin_alloca(p->num_funcs * sizeof(const halide_profiler_func_stats *));

        for (int t = 0; t < tree_count; t++) {
            int i = tree_order[t];
            const halide_profiler_func_stats *fs = p->funcs + i;
            if ((fs->kind == halide_profiler_func_kind_overhead ||
                 fs->kind == halide_profiler_func_kind_thread_idle) &&
                fs->time == 0) {
                continue;
            }
            if ((fs->kind == halide_profiler_func_kind_malloc ||
                 fs->kind == halide_profiler_func_kind_free) &&
                p->num_allocs == 0) {
                continue;
            }
            f_stats[f_stats_count++] = fs;
        }

        // ---- Per-Func rolled-up stats -----------------------------------
        //
        // A Func may have multiple instances in this stats array (different
        // inlining chains, or an unscheduled Func realized separately under
        // each caller). The per-instance rows are useful for display, but
        // for warnings we want one shot per Func, against Func-wide totals.
        // Sum the counter region of every instance into a single aggregate
        // keyed on canonical_id; identity fields come from the canonical
        // entry; peaks take the max.
        //
        // Note this is a different kind of aggregation from cum_stats: that
        // one sums children's stats into a parent (subtree totals). This one
        // sums siblings sharing a name into a single per-Func entry.
        //
        // The counter region is every field from memory_total to the end of
        // the struct: all uint64_t and contiguous, so we treat it as a
        // uint64_t[] and blindly add it. Adding a new counter then requires
        // no changes here. The non-summable identity fields (including
        // counters_approximated) all sit before memory_total, so they're
        // untouched by the blind add and handled explicitly.
        constexpr size_t counter_offset = __builtin_offsetof(halide_profiler_func_stats, memory_total);
        constexpr size_t counter_bytes = sizeof(halide_profiler_func_stats) - counter_offset;
        constexpr int num_counter_words = (int)(counter_bytes / sizeof(uint64_t));

        size_t canon_fs_size = p->num_funcs * sizeof(halide_profiler_func_stats);
        size_t canon_cs_size = p->num_funcs * sizeof(halide_profiler_func_stats);
        halide_profiler_func_stats *canon_fs =
            (halide_profiler_func_stats *)__builtin_alloca(canon_fs_size);
        halide_profiler_func_stats *canon_cs =
            (halide_profiler_func_stats *)__builtin_alloca(canon_cs_size);
        __builtin_memset(canon_fs, 0, canon_fs_size);
        __builtin_memset(canon_cs, 0, canon_cs_size);
        // canonical_id <= i for every instance, so a single forward pass
        // initializes each aggregate's identity fields when it hits the
        // canonical entry, then folds later non-canonical instances into it.
        for (int i = 0; i < p->num_funcs; i++) {
            const halide_profiler_func_stats &src = p->funcs[i];
            int c = src.canonical_id;
            halide_profiler_func_stats &dst = canon_fs[c];
            if (i == c) {
                // Identity / non-summable fields come from the canonical entry.
                dst.name = src.name;
                dst.ir_name = src.ir_name;
                dst.parent = src.parent;
                dst.canonical_id = c;
                dst.kind = src.kind;
                dst.buffer_func_id = src.buffer_func_id;
            }
            // If any instance's counters are approximate, so is the aggregate.
            dst.counters_approximated |= src.counters_approximated;
            dst.time += src.time;
            if (src.memory_peak > dst.memory_peak) {
                dst.memory_peak = src.memory_peak;
            }
            if (src.stack_peak > dst.stack_peak) {
                dst.stack_peak = src.stack_peak;
            }
            // Blind-add the counter region (everything from memory_total
            // onwards in the struct).
            uint64_t *dst_counters = (uint64_t *)((char *)&dst + counter_offset);
            const uint64_t *src_counters = (const uint64_t *)((const char *)&src + counter_offset);
            for (int j = 0; j < num_counter_words; j++) {
                dst_counters[j] += src_counters[j];
            }

            halide_profiler_func_stats &dst_cs = canon_cs[c];
            dst_cs.time += cum_stats[i].time;
            dst_cs.active_threads_numerator += cum_stats[i].active_threads_numerator;
            dst_cs.active_threads_denominator += cum_stats[i].active_threads_denominator;
            dst_cs.parallel_tasks += cum_stats[i].parallel_tasks;
        }

        // ---- Heuristic warnings -----------------------------------------
        //
        // Many counters are recorded but only a few are shown in the table.
        // For everything else, the `rule` function below scans each Func's
        // rolled-up stats and reports a numbered warning when the schedule
        // looks suspicious. Each Func's row gets a "notes" cell listing the
        // numbers of the warnings that apply; the messages themselves print
        // after the table. Because warnings fire per-Func (on the canonical
        // aggregate), every instance of the same Func shows the same numbers.
        //
        // Each rule's trigger condition and message body live in the same
        // case, sharing locally-computed metrics. The function is called
        // with emit=false during the pre-scan to discover firings, and again
        // with emit=true to render each warning's text.
        struct WarningEntry {
            int canonical_id;
            int rule_id;
        };
        constexpr int max_warnings = 256;
        WarningEntry *warnings = (WarningEntry *)__builtin_alloca(max_warnings * sizeof(WarningEntry));
        int num_warnings = 0;

        int num_threads = halide_get_num_threads();
        if (num_threads < 1) {
            num_threads = 1;
        }

        // To add a new warning: add an entry to this enum (before
        // num_warning_kinds) and a matching case in the rule() lambda. The
        // position in the enum doesn't matter; the switch dispatches by name.
        enum WarningKind {
            warning_allocs_in_parallel_loop,
            warning_poor_thread_utilization_many_loops,
            warning_poor_thread_utilization_fine_tasks,
            warning_too_few_parallel_tasks,
            warning_not_parallelized,
            warning_high_recompute,
            warning_could_compute_further_inside,
            warning_no_vector_ops,
            warning_more_gathers_than_vector_loads,
            warning_more_scatters_than_vector_stores,
            warning_many_scalar_stores,
            warning_narrow_vector_stores,
            warning_approximated_counters,
            warning_device_bouncing,
            num_warning_kinds
        };

        // Returns true if warning `w` fires for `fs`. When `emit` is true,
        // also writes the warning message to sstr (using the same metrics
        // the trigger condition reads).
        auto rule = [&](const halide_profiler_func_stats *fs,
                        const halide_profiler_func_stats *cs,
                        WarningKind w,
                        bool emit) -> bool {
            float threads_avg = cs->active_threads_numerator /
                                (cs->active_threads_denominator + 1e-10f);
            uint64_t tasks_per_run = fs->parallel_tasks / p->runs;
            uint64_t loops_per_run = fs->parallel_loops / p->runs;
            bool poor_thread_utilization = threads_avg < num_threads * 0.75f;
            // Recompute = points-actually-computed / points-required-at-root.
            float recompute = fs->points_required_at_root ?
                                  (fs->points_computed / (float)fs->points_required_at_root) :
                                  0.f;
            float ms_per_task = (cs->time / (fs->parallel_tasks + 1e-10f)) * 1e-6f;
            uint64_t total_vector_loads = fs->vector_loads + fs->gathers;
            uint64_t total_vector_stores = fs->vector_stores + fs->scatters;
            uint64_t total_stores = fs->scalar_stores + fs->vector_stores + fs->scatters;
            bool vector_loads_or_stores = total_vector_loads + total_vector_stores != 0;

            // Rules we want to check for *every* Func, even cheap ones.
            switch (w) {
            case warning_allocs_in_parallel_loop:
                if (fs->parallel_loops == 0 &&
                    cs->parallel_tasks != 0 &&
                    fs->num_allocs > fs->parallel_tasks) {
                    if (emit) {
                        sstr << fs->name << " was realized inside " << (cs->parallel_tasks / p->runs)
                             << " parallel tasks, yet made " << (fs->num_allocs / p->runs)
                             << " heap allocations. Consider hoisting storage for the "
                             << "Func to the parallel loop to cut down on the number of "
                             << "heap allocations, or using .store_in(MemoryType::Stack).";
                    }
                    return true;
                }
                return false;
            case warning_approximated_counters:
                if (fs->counters_approximated) {
                    if (emit) {
                        sstr << fs->name << " has counter contributions that could not be "
                             << "exactly accumulated (e.g. hoisted out of a GPU kernel via "
                             << "an upper-bound substitution, or across an IfThenElse with an "
                             << "impure condition). Its numerical counters are conservative "
                             << "upper bounds rather than exact totals.";
                    }
                    return true;
                }
                return false;
            default:
                break;
            }

            // Skip anything that takes less than 1% of total runtime
            // (including all children).
            float frac_time = (float)cs->time / (float)(p->time + 1);
            if (frac_time < 0.01) {
                return false;
            }

            switch (w) {
            case warning_poor_thread_utilization_many_loops:
                // Significant func with low thread utilization that's also
                // launching many parallel loops -- thread pool overhead is
                // probably eating the parallelism gains.
                if (poor_thread_utilization &&
                    loops_per_run > 1) {
                    if (emit) {
                        sstr << fs->name << " launches " << loops_per_run
                             << " parallel loops and shows poor utilization of the "
                             << "thread pool. Ensure the parallel loop is the outermost "
                             << "one. Fuse multiple nested parallel loops into one with "
                             << "Func::fuse. If this Func has multiple update stages, "
                             << "consider wrapping them in a single parallel outer "
                             << "loop with .in().";
                    }
                    return true;
                }
                return false;
            case warning_poor_thread_utilization_fine_tasks:
                // Very high task launch rate -- the inner loop is too
                // fine-grained, so per-task overhead drowns out the work.
                if (poor_thread_utilization &&
                    tasks_per_run > (uint64_t)num_threads * 4) {
                    if (emit) {
                        sstr << fs->name << " spawns " << tasks_per_run / loops_per_run
                             << " parallel tasks per parallel loop and shows poor utilization"
                             << " of the thread pool. The parallel loop may be too fine-grained."
                             << " Consider splitting it into a parallel outer loop and a serial"
                             << " inner loop. Each task currently takes " << ms_per_task << "ms.";
                    }
                    return true;
                }
                return false;
            case warning_too_few_parallel_tasks:
                // Too few parallel tasks per run to keep the thread pool
                // busy -- the loop is too coarse-grained.
                if (fs->parallel_tasks > 0 &&
                    tasks_per_run < (uint64_t)num_threads) {
                    if (emit) {
                        sstr << fs->name << "'s parallel loop has only " << tasks_per_run
                             << " task" << (tasks_per_run == 1 ? "" : "s")
                             << " per run, fewer than the " << num_threads
                             << " available threads; the loop may be too coarse-grained. "
                             << "Consider either splitting it more finely or finding other "
                             << "loops that can be parallel too. Each task currently takes "
                             << ms_per_task << "ms.";
                    }
                    return true;
                }
                return false;
            case warning_not_parallelized:
                // Not parallelized at all.
                if (!serial &&
                    fs->parent == -1 &&
                    fs->parallel_loops == 0) {
                    if (emit) {
                        sstr << fs->name << " is compute_root but not parallelized, while "
                             << "some other Funcs are. Consider parallelizing it.";
                    }
                    return true;
                }
                return false;
            case warning_device_bouncing: {
                // Look for copy synthetics anywhere in the pipeline whose
                // buffer_func_id points at this Func. Fire only when BOTH
                // directions exist -- a Func whose buffer is copied both to
                // host and to device within the same pipeline run is bouncing
                // between devices, regardless of which scope each copy ended
                // up in. A single one-way copy is ordinary pipeline I/O and
                // shouldn't trigger.
                int my_canonical = fs->canonical_id;
                bool has_copy_to_host = false;
                bool has_copy_to_device = false;
                for (int i = 0; i < p->num_funcs; i++) {
                    const halide_profiler_func_stats *c = p->funcs + i;
                    if (c->buffer_func_id != my_canonical) {
                        continue;
                    }
                    if (c->kind == halide_profiler_func_kind_copy_to_host) {
                        has_copy_to_host = true;
                    } else if (c->kind == halide_profiler_func_kind_copy_to_device) {
                        has_copy_to_device = true;
                    }
                }
                if (has_copy_to_host && has_copy_to_device) {
                    if (emit) {
                        sstr << fs->name << " has stages computing on different devices, "
                             << "forcing host<->device buffer transfers between stages of "
                             << "the same Func. This usually means an update definition "
                             << "was left unscheduled or scheduled on the wrong device. "
                             << "Schedule all update definitions of " << fs->name
                             << " to compute on the same device as the pure definition.";
                    }
                    return true;
                }
                return false;
            }
            default:
                break;
            }

            // For rules below here, we only care if the self time is more
            // than 1%.
            float self_time = fs->time / (float)p->time;
            if (self_time < 0.01) {
                return false;
            }

            switch (w) {
            case warning_high_recompute:
                // High redundant recompute. Only fires on non-inlined Funcs:
                // for inlined Funcs the textual call count is a poor proxy for
                // real work, since LLVM's LICM / constant-folding routinely
                // makes the visible "recompute" disappear.
                if (recompute > 2.0f &&
                    fs->parent >= 0) {
                    if (emit) {
                        sstr << fs->name << " redundantly recomputes each value " << recompute
                             << " times on average. ";
                        // The recompute factorizes into three independent
                        // stages whose product is the total: root->realization
                        // (redundant realizations), realization->production
                        // (sliding-window failure), and production->computed
                        // (tail strategy / split factors). Name each stage that
                        // contributes meaningfully, so the advice points only at
                        // causes that are actually present.
                        uint64_t at_root = fs->points_required_at_root;
                        uint64_t at_real = fs->points_required_at_realization;
                        uint64_t at_prod = fs->points_required_at_production;
                        float a = at_root ? (float)at_real / at_root : 1.0f;
                        float b = at_real ? (float)at_prod / at_real : 1.0f;
                        float c = at_prod ? (float)fs->points_computed / at_prod : 1.0f;
                        const float significant = 1.1f;
                        if (a > significant) {
                            sstr << "The region realized across all store_at sites is " << a
                                 << "x the root footprint; consider a store_at/compute_at "
                                 << "location further outwards in the parent's loop nest. ";
                        }
                        if (b > significant) {
                            sstr << "The points required at the compute_at site are " << b
                                 << "x those at the store_at site; sliding window optimization "
                                 << "may have failed. ";
                        }
                        if (c > significant) {
                            sstr << "The points actually computed are " << c
                                 << "x those required at the compute_at site; the schedule may "
                                 << "be using excessively large split factors or a wasteful tail "
                                 << "strategy. ";
                        }
                    }
                    return true;
                }
                return false;
            case warning_could_compute_further_inside:
                // The inverse of high_recompute: a more aggressive compute_at
                // would be possible without incurring recompute. Only trigger
                // if there's a heap allocation, otherwise it probably doesn't
                // matter (the value may already be in registers).
                if (recompute < 2.0f &&
                    fs->num_allocs > 0 &&
                    fs->points_required_inwards > 0 &&
                    fs->productions_if_inwards > fs->productions &&
                    fs->points_required_inwards < 1.01 * fs->points_required_at_realization) {
                    if (emit) {
                        sstr << fs->name << " could be computed further inside the loop nest "
                             << "of its consumers without incurring significant redundant recompute.";
                    }
                    return true;
                }
                return false;
            case warning_no_vector_ops:
                if (!vector_loads_or_stores) {
                    if (emit) {
                        sstr << fs->name << " performs no vector loads or stores. Ensure it is"
                             << " vectorized.";
                    }
                    return true;
                }
                return false;
            case warning_more_gathers_than_vector_loads:
                if (fs->gathers > fs->vector_loads) {
                    if (emit) {
                        sstr << fs->name << " performs more vector gathers than dense vector "
                             << "loads (";
                        emit_si(fs->gathers);
                        sstr << " vs ";
                        emit_si(fs->vector_loads);
                        sstr << "). It may be possible to improve performance by vectorizing "
                             << "a different Var, precomputing boundary conditions, or by "
                             << "reordering the storage layout of Funcs that this one calls.";
                    }
                    return true;
                }
                return false;
            case warning_more_scatters_than_vector_stores:
                if (fs->scatters > fs->vector_stores) {
                    if (emit) {
                        sstr << fs->name << " performs more vector scatters than dense vector "
                             << "stores (";
                        emit_si(fs->scatters);
                        sstr << " vs ";
                        emit_si(fs->vector_stores);
                        sstr << "). It may be possible to improve performance by vectorizing a "
                             << "different Var, or by reordering the storage layout of this Func.";
                    }
                    return true;
                }
                return false;
            case warning_many_scalar_stores:
                if (vector_loads_or_stores &&
                    total_vector_stores <= fs->scalar_stores * 10) {
                    if (emit) {
                        sstr << "A significant fraction of the stores to " << fs->name << " are scalar: ";
                        emit_si(fs->scalar_stores);
                        sstr << " out of ";
                        emit_si(total_vector_stores + fs->scalar_stores);
                        sstr << ". There may be an update definition that was not vectorized.";
                    }
                    return true;
                }
                return false;
            case warning_narrow_vector_stores:
                if (total_vector_stores > fs->scalar_stores * 10 &&
                    fs->bytes_stored < total_vector_stores * p->native_vector_bytes) {
                    if (emit) {
                        sstr << "Stores to " << fs->name << " only write an average of "
                             << fs->bytes_stored / total_stores << " bytes each. "
                             << "This is less than the machine native vector width. Consider "
                             << "using wider vectors.";
                    }
                    return true;
                }
                return false;
            default:
                return false;
            }
        };

        for (int f = 0; f < f_stats_count; f++) {
            const halide_profiler_func_stats *fs = f_stats[f];
            int idx = (int)(fs - p->funcs);
            // Run each rule once per Func, on the canonical instance only.
            if (fs->canonical_id != idx) {
                continue;
            }
            // Rules only apply to real Funcs -- skip bookkeeping slots
            // (overhead, thread idle, malloc, free) and synthesized
            // buffer-copy timing entries.
            if (fs->kind != halide_profiler_func_kind_func) {
                continue;
            }
            const halide_profiler_func_stats *agg_fs = &canon_fs[idx];
            const halide_profiler_func_stats *agg_cs = &canon_cs[idx];
            for (int w = 0; w < num_warning_kinds; w++) {
                if (rule(agg_fs, agg_cs, (WarningKind)w, /*emit=*/false) &&
                    num_warnings < max_warnings) {
                    warnings[num_warnings++] = {idx, w};
                }
            }
        }

        // Scratch for emit_name below: the ancestors of the Func being
        // named, outermost first. A Func's depth is bounded by the number of
        // entries in the pipeline.
        int *lineage = (int *)__builtin_alloca(p->num_funcs * sizeof(int));

        // Func name slot, including a tree-art indent. One column per
        // tree level: │ continues an ancestor's subtree; ├/└ are this
        // row's connector. Glyphs and ANSI escapes contribute zero
        // visible width but multiple bytes, hence the byte-target dance.
        auto emit_name = [&](const halide_profiler_func_stats *fs, int width) {
            uint64_t target = sstr.size() + width;
            sstr << "  ";
            int idx = (int)(fs - p->funcs);
            int depth = func_depth[idx];
            if (depth > 0) {
                int j = idx;
                for (int k = depth; k > 0; k--) {
                    lineage[k - 1] = j;
                    j = p->funcs[j].parent;
                }
                // Returns the count of bytes emitted that don't count
                // toward visible width.
                auto emit_glyph = [&](const char *glyph) -> uint64_t {
                    uint64_t before = sstr.size();
                    if (support_colors) {
                        sstr << "\033[38;5;238m" << glyph << "\033[39m";
                    } else {
                        sstr << glyph;
                    }
                    return sstr.size() - before - 1;
                };
                for (int k = 0; k < depth - 1; k++) {
                    if (is_last_sibling[lineage[k]]) {
                        sstr << " ";
                    } else {
                        target += emit_glyph("\xe2\x94\x82");  // │
                    }
                }
                if (is_last_sibling[lineage[depth - 1]]) {
                    target += emit_glyph("\xe2\x94\x94");  // └
                } else {
                    target += emit_glyph("\xe2\x94\x9c");  // ├
                }
            }
            sstr << fs->name;
            truncate_bytes_to(target);
            pad_bytes_to(target);
        };

        auto print_func_row = [&](const halide_profiler_func_stats *fs,
                                  const halide_profiler_func_stats *cs) {
            sstr.clear();
            const char *row_template = func_row;
            if (fs->kind == halide_profiler_func_kind_allocation) {
                row_template = allocation_func_row;
            }
            apply_template(row_template, [&](char c, int w) {
                switch (c) {
                case 'N':
                    emit_name(fs, w);
                    break;
                case 'T':
                    emit_time(fs->time, p->billed_runs ? p->billed_runs : 1, w);
                    break;
                case 'P':
                    emit_percentage(fs->time, p->time, w);
                    break;
                case 'H':
                    if (cs->time) {
                        // NB: cumulative
                        float t = (cs->active_threads_numerator /
                                   (cs->active_threads_denominator + 1e-10f));
                        emit_float(t, w);
                    } else {
                        pad_bytes_to(sstr.size() + w);
                    }
                    break;
                case 'L':
                    emit_normalized_counter(fs->parallel_loops, p->runs, w,
                                            counter_is_approximate(fs, counter_parallel_loops));
                    break;
                case 'K':
                    emit_normalized_counter(fs->parallel_tasks, p->runs, w,
                                            counter_is_approximate(fs, counter_parallel_tasks));
                    break;
                case 'A':
                    emit_normalized_counter(fs->num_allocs, p->runs, w,
                                            counter_is_approximate(fs, counter_num_allocs));
                    break;
                case 'M':
                    emit_counter(fs->num_allocs ? fs->memory_peak : fs->stack_peak, w);
                    break;
                case 'V':
                    if (fs->num_allocs) {
                        emit_counter(fs->memory_total / fs->num_allocs, w,
                                     counter_is_approximate(fs, counter_memory_total));
                    } else {
                        pad_bytes_to(sstr.size() + w);
                    }
                    break;
                case 'R': {
                    // points_required_at_root is billed only to the
                    // canonical instance; look it up there. Use the
                    // points_computed counter (pure-def stage-0 stores
                    // by lane count, summed across instances) so the
                    // ratio reflects what was actually computed, not
                    // just the realize-box-size machinery.
                    uint64_t at_root = p->funcs[fs->canonical_id].points_required_at_root;
                    if (at_root) {
                        float recompute = (fs->points_computed / (float)at_root);
                        emit_float(recompute, w,
                                   counter_is_approximate(fs, counter_points_computed));
                    } else {
                        pad_bytes_to(sstr.size() + w);
                    }
                    break;
                }
                case 'Y': {
                    // Notes cell: comma-separated numbers of the warnings
                    // that apply to this Func. Warnings fire per-Func (on the
                    // canonical instance), so every instance with the same
                    // canonical_id shows the same numbers. Truncated if more
                    // notes than the cell can hold.
                    uint64_t target = sstr.size() + w;
                    bool first = true;
                    for (int wi = 0; wi < num_warnings; wi++) {
                        if (warnings[wi].canonical_id == fs->canonical_id) {
                            if (!first && sstr.size() + 1 < target) {
                                sstr << ",";
                            }
                            if (sstr.size() < target) {
                                sstr << (wi + 1);
                            }
                            first = false;
                        }
                    }
                    truncate_bytes_to(target);
                    pad_bytes_to(target);
                    break;
                }
                case '|':
                    // Column separator, dimmed so the data stands out.
                    for (int i = 0; i < w; i++) {
                        if (support_colors) {
                            sstr << "\033[38;5;238m\xe2\x94\x82\033[39m";
                        } else {
                            sstr << "\xe2\x94\x82";
                        }
                    }
                    break;
                case 'Z': {
                    // Centered "(allocation)" placeholder in the time
                    // column for hoist_storage allocation rows.
                    uint64_t target = sstr.size() + w;
                    const char *text = "(allocation)";
                    int text_len = 0;
                    while (text[text_len]) {
                        text_len++;
                    }
                    int pad_left = (w > text_len) ? (w - text_len) / 2 : 0;
                    for (int i = 0; i < pad_left; i++) {
                        sstr << " ";
                    }
                    if (support_colors) {
                        uint64_t before = sstr.size();
                        sstr << "\033[38;5;245m" << text << "\033[39m";
                        target += (sstr.size() - before) - text_len;
                    } else {
                        sstr << text;
                    }
                    truncate_bytes_to(target);
                    pad_bytes_to(target);
                    break;
                }
                default:
                    emit_literal_run(c, w);
                    break;
                }
            });
            sstr << "\n";
            halide_print(user_context, sstr.str());
        };

        auto print_legend_row = [&](const char *row) {
            sstr.clear();
            if (support_colors) {
                sstr << "\033[38;5;245m\033[3m";
            }
            char buf[2] = {0, 0};
            for (const char *c = row; *c; c++) {
                if (*c == '|') {
                    if (support_colors) {
                        sstr << "\033[38;5;238m\xe2\x94\x82\033[38;5;245m";
                    } else {
                        sstr << "\xe2\x94\x82";
                    }
                } else {
                    buf[0] = *c;
                    sstr << buf;
                }
            }
            if (support_colors) {
                sstr << "\033[0m";
            }
            sstr << "\n";
            halide_print(user_context, sstr.str());
        };
        print_legend_row(column_legend_row_1);
        print_legend_row(column_legend_row_2);

        for (int i = 0; i < f_stats_count; i++) {
            const halide_profiler_func_stats *fs = f_stats[i];
            const halide_profiler_func_stats *cs = cum_stats + (fs - p->funcs);
            print_func_row(fs, cs);
        }

        // ---- Warning messages -------------------------------------------
        //
        // The per-Func rules discovered above are rendered here, plus a few
        // pipeline-wide heuristics that don't attach to a single Func. Wrap
        // at the table width so the messages don't run past its right edge.

        // Warn if not enough pipeline samples.
        bool too_few_samples = p->samples < 100;

        // Warn if more than 10% of the time was spent in unnamed Funcs and
        // there are at least three of them.
        uint64_t anon_time = 0;
        int anon_funcs = 0;
        for (int i = 0; i < p->num_funcs; i++) {
            const char *name = p->funcs[i].name;
            bool anon = name[0] == 'f';
            for (int j = 1; name[j]; j++) {
                anon &= name[j] >= '0' && name[j] <= '9';
            }
            if (anon) {
                anon_funcs++;
                anon_time += p->funcs[i].time;
            }
        }
        bool too_many_anon_funcs = anon_funcs >= 3 && anon_time * 10 > p->time;

        // Warn if the pipeline allocates at least 100MB and spends at least
        // 10% of its time freeing it. The free bookkeeping slot's time is
        // what we sampled while halide_free was running.
        uint64_t free_time = 0;
        for (int i = 0; i < p->num_funcs; i++) {
            if (p->funcs[i].kind == halide_profiler_func_kind_free) {
                free_time = p->funcs[i].time;
                break;
            }
        }
        bool expensive_free =
            p->memory_peak > 100 * 1000 * 1000 &&
            free_time * 10 > p->time;

        // Text of the pipeline-level (non-Func-specific) warnings, appended to
        // sstr. Factored out so the report and the JSON output below render
        // identical wording. k: 0 = anon names, 1 = too few samples, 2 = free.
        auto append_pipeline_warning = [&](int k) {
            if (k == 0) {
                sstr << anon_funcs << " Funcs have auto-generated names and "
                     << "collectively take up a significant fraction of the total runtime. "
                     << "Consider giving them explicit names by passing a string to the "
                     << "Func constructor. This will make this profile easier to read.";
            } else if (k == 1) {
                sstr << "Only " << p->samples
                     << " profiling samples taken. Consider running the "
                     << "pipeline more times in a loop for more accurate results.";
            } else {
                sstr << "The pipeline allocates a significant amount of memory, and a "
                     << "lot of time is spent freeing it. Either fuse stages more aggressively "
                     << "to use less memory, or consider a using caching allocator with "
                     << "retention enabled to make freeing it cheaper.";
            }
        };
        auto pipeline_warning_fired = [&](int k) {
            return (k == 0 && too_many_anon_funcs) ||
                   (k == 1 && too_few_samples) ||
                   (k == 2 && expensive_free);
        };
        const bool any_pipeline_warning =
            too_few_samples || too_many_anon_funcs || expensive_free;
        // print_wrapped doesn't understand non-printing characters, and the
        // JSON warnings below must not contain them either.
        bool old_support_colors = support_colors;
        support_colors = false;
        if (num_warnings || any_pipeline_warning) {
            halide_print(user_context, " Performance warnings:\n");
            int max_cols = (int)strlen(func_row);

            for (int k = 0; k < 3; k++) {
                if (!pipeline_warning_fired(k)) {
                    continue;
                }
                sstr.clear();
                sstr << "  - ";
                append_pipeline_warning(k);
                sstr << "\n";
                print_wrapped(user_context, 4, max_cols, sstr.str());
            }
            for (int w = 0; w < num_warnings; w++) {
                sstr.clear();
                sstr << "  " << (w + 1) << ") ";
                int cid = warnings[w].canonical_id;
                rule(&canon_fs[cid], &canon_cs[cid], (WarningKind)warnings[w].rule_id, /*emit=*/true);
                sstr << "\n";
                print_wrapped(user_context, 5, max_cols, sstr.str());
            }
        }

        // Render this pipeline's warnings as JSON array strings for the JSON
        // pass below (kept separate from the text formatting above, and bounded
        // so a too-long array is dropped rather than left truncated/invalid).
        // Pipeline-level warnings go in a top-level array; per-Func warnings are
        // grouped by canonical id and nested into each Func's entry.
        if (pipeline_warnings && any_pipeline_warning) {
            StringStreamPrinter<16384> wjson(user_context);
            wjson << "[";
            bool first = true;
            for (int k = 0; k < 3; k++) {
                if (!pipeline_warning_fired(k)) {
                    continue;
                }
                sstr.clear();
                append_pipeline_warning(k);
                if (!json_append_escaped(wjson, first, sstr.str())) {
                    break;
                }
            }
            wjson << "]";
            pipeline_warnings[pipeline_pos] = (char *)malloc(wjson.size() + 1);
            halide_abort_if_false(user_context, pipeline_warnings[pipeline_pos] != nullptr);
            memcpy(pipeline_warnings[pipeline_pos], wjson.str(), wjson.size() + 1);
        }
        // Per-Func warnings fire on the canonical Func (every instance sharing a
        // name shows the same set), so group them by canonical id. A Func's JSON
        // entry looks up its own canonical id.
        if (pipeline_func_warnings && num_warnings) {
            char **fw = (char **)malloc(p->num_funcs * sizeof(char *));
            halide_abort_if_false(user_context, fw != nullptr);
            __builtin_memset(fw, 0, p->num_funcs * sizeof(char *));
            for (int c = 0; c < p->num_funcs; c++) {
                bool has = false;
                for (int w = 0; w < num_warnings; w++) {
                    if (warnings[w].canonical_id == c) {
                        has = true;
                        break;
                    }
                }
                if (!has) {
                    continue;
                }
                StringStreamPrinter<16384> cjson(user_context);
                cjson << "[";
                bool cfirst = true;
                for (int w = 0; w < num_warnings; w++) {
                    if (warnings[w].canonical_id != c) {
                        continue;
                    }
                    sstr.clear();
                    rule(&canon_fs[c], &canon_cs[c], (WarningKind)warnings[w].rule_id, /*emit=*/true);
                    if (!json_append_escaped(cjson, cfirst, sstr.str())) {
                        break;
                    }
                }
                cjson << "]";
                fw[c] = (char *)malloc(cjson.size() + 1);
                halide_abort_if_false(user_context, fw[c] != nullptr);
                memcpy(fw[c], cjson.str(), cjson.size() + 1);
            }
            pipeline_func_warnings[pipeline_pos] = fw;
        }
        support_colors = old_support_colors;

        sstr.clear();
        emit_dim(horiz_rule);
        halide_print(user_context, sstr.str());
    }

    if (json_path) {
        // Dump the raw stats to a JSON file for offline analysis.
        void *f = halide_fopen(json_path, "w");
        if (f) {
            StringStreamPrinter<4096> json(user_context);

            auto flush = [&]() {
                if (json.size() > 0) {
                    fwrite(json.str(), json.size(), 1, f);
                    json.clear();
                }
            };

            // Emit a JSON-escaped string literal (handles " and \).
            auto str = [&](const char *s) {
                json << "\"";
                char one[2] = {0, 0};
                for (const char *q = s; *q; q++) {
                    if (*q == '"' || *q == '\\') {
                        json << "\\";
                    }
                    one[0] = *q;
                    json << one;
                }
                json << "\"";
            };

            // Helper for emitting a uint64 counter as a JSON field.
            auto field_u64 = [&](const char *indent, const char *name, uint64_t v, bool last = false) {
                json << indent;
                str(name);
                json << ": " << v;
                json << (last ? "\n" : ",\n");
            };
            auto field_i = [&](const char *indent, const char *name, int v, bool last = false) {
                json << indent;
                str(name);
                json << ": " << v;
                json << (last ? "\n" : ",\n");
            };
            auto field_str = [&](const char *indent, const char *name, const char *v, bool last = false) {
                json << indent;
                str(name);
                json << ": ";
                str(v);
                json << (last ? "\n" : ",\n");
            };
            auto field_float = [&](const char *indent, const char *name, float v, bool last = false) {
                json << indent;
                str(name);
                json << ": " << v;
                json << (last ? "\n" : ",\n");
            };

            json << "{\n  \"pipelines\": [";
            bool first_pipeline = true;
            int json_pipeline_pos = -1;
            for (halide_profiler_pipeline_stats *pp = s->pipelines; pp;
                 pp = (halide_profiler_pipeline_stats *)(pp->next)) {
                json_pipeline_pos++;
                json << (first_pipeline ? "\n" : ",\n");
                first_pipeline = false;

                json << "    {\n";
                field_str("      ", "name", pp->name);
                field_i("      ", "runs", pp->runs);
                field_i("      ", "billed_runs", pp->billed_runs);
                field_i("      ", "samples", pp->samples);
                field_i("      ", "num_allocs", pp->num_allocs);
                field_u64("      ", "time_ns", pp->time);
                field_u64("      ", "memory_current", pp->memory_current);
                field_u64("      ", "memory_peak", pp->memory_peak);
                field_u64("      ", "memory_total", pp->memory_total);
                field_u64("      ", "active_threads_numerator", pp->active_threads_numerator);
                field_u64("      ", "active_threads_denominator", pp->active_threads_denominator);
                field_u64("      ", "native_vector_bytes", pp->native_vector_bytes);
                json << "      \"funcs\": [";

                // The subtree-cumulative stats, computed once while printing the
                // text report above (see pipeline_cumulative). Null if an
                // allocation failed or the pipeline was skipped in the text
                // pass, in which case the cumulative block is omitted.
                const halide_profiler_func_stats *cumulative =
                    pipeline_cumulative[json_pipeline_pos];

                for (int i = 0; i < pp->num_funcs; i++) {
                    json << (i == 0 ? "\n" : ",\n");
                    const halide_profiler_func_stats *fs = &pp->funcs[i];
                    json << "        {\n";
                    field_str("          ", "name", fs->name);
                    field_str("          ", "ir_name", fs->ir_name);
                    field_i("          ", "parent", fs->parent);
                    field_i("          ", "canonical_id", fs->canonical_id);
                    field_i("          ", "kind", fs->kind);
                    field_i("          ", "buffer_func_id", fs->buffer_func_id);
                    field_u64("          ", "counters_approximated", fs->counters_approximated);
                    field_u64("          ", "time_ns", fs->time);
                    field_u64("          ", "memory_current", fs->memory_current);
                    field_u64("          ", "memory_peak", fs->memory_peak);
                    field_u64("          ", "memory_total", fs->memory_total);
                    field_u64("          ", "stack_peak", fs->stack_peak);
                    field_u64("          ", "active_threads_numerator", fs->active_threads_numerator);
                    field_u64("          ", "active_threads_denominator", fs->active_threads_denominator);
                    field_u64("          ", "num_allocs", fs->num_allocs);
                    field_u64("          ", "parallel_loops", fs->parallel_loops);
                    field_u64("          ", "parallel_tasks", fs->parallel_tasks);
                    field_u64("          ", "points_required_at_root", fs->points_required_at_root);
                    field_u64("          ", "points_computed", fs->points_computed);
                    field_u64("          ", "scalar_loads", fs->scalar_loads);
                    field_u64("          ", "vector_loads", fs->vector_loads);
                    field_u64("          ", "gathers", fs->gathers);
                    field_u64("          ", "bytes_loaded", fs->bytes_loaded);
                    field_u64("          ", "scalar_stores", fs->scalar_stores);
                    field_u64("          ", "vector_stores", fs->vector_stores);
                    field_u64("          ", "scatters", fs->scatters);
                    field_u64("          ", "bytes_stored", fs->bytes_stored);
                    field_u64("          ", "realizations", fs->realizations);
                    field_u64("          ", "productions", fs->productions);
                    field_u64("          ", "points_required_at_realization", fs->points_required_at_realization);
                    field_u64("          ", "points_required_at_production", fs->points_required_at_production);
                    field_u64("          ", "points_required_inwards", fs->points_required_inwards);
                    field_u64("          ", "productions_if_inwards", fs->productions_if_inwards);
                    // The recompute ratio shown in the report's recompute
                    // column: points computed / points required at root
                    // (billed to the canonical entry).
                    {
                        uint64_t at_root = pp->funcs[fs->canonical_id].points_required_at_root;
                        float recompute = at_root ? (float)fs->points_computed / at_root : 0.0f;
                        field_float("          ", "recompute", recompute,
                                    /*last=*/false);
                    }
                    if (cumulative) {
                        // Subtree rollup: this Func plus all its descendants.
                        // Every field is a sum EXCEPT parallel_tasks, which
                        // (like the report) is the latched task count — the
                        // parallel-loop task count this Func runs under,
                        // inherited from its parent if it has none of its own,
                        // not a sum over the subtree.
                        // The block is many fields; flush first so it can't
                        // overflow json's fixed-size buffer.
                        flush();
                        const halide_profiler_func_stats *cum = &cumulative[i];
                        json << "          \"cumulative\": {\n";
                        field_u64("            ", "time_ns", cum->time);
                        field_u64("            ", "memory_peak", cum->memory_peak);
                        field_u64("            ", "stack_peak", cum->stack_peak);
                        field_u64("            ", "memory_total", cum->memory_total);
                        field_u64("            ", "active_threads_numerator", cum->active_threads_numerator);
                        field_u64("            ", "active_threads_denominator", cum->active_threads_denominator);
                        field_u64("            ", "num_allocs", cum->num_allocs);
                        field_u64("            ", "parallel_loops", cum->parallel_loops);
                        field_u64("            ", "parallel_tasks", cum->parallel_tasks);
                        field_u64("            ", "points_required_at_root", cum->points_required_at_root);
                        field_u64("            ", "points_computed", cum->points_computed);
                        field_u64("            ", "scalar_loads", cum->scalar_loads);
                        field_u64("            ", "vector_loads", cum->vector_loads);
                        field_u64("            ", "gathers", cum->gathers);
                        field_u64("            ", "bytes_loaded", cum->bytes_loaded);
                        field_u64("            ", "scalar_stores", cum->scalar_stores);
                        field_u64("            ", "vector_stores", cum->vector_stores);
                        field_u64("            ", "scatters", cum->scatters);
                        field_u64("            ", "bytes_stored", cum->bytes_stored);
                        field_u64("            ", "realizations", cum->realizations);
                        field_u64("            ", "productions", cum->productions);
                        field_u64("            ", "points_required_at_realization", cum->points_required_at_realization);
                        field_u64("            ", "points_required_at_production", cum->points_required_at_production);
                        field_u64("            ", "points_required_inwards", cum->points_required_inwards);
                        field_u64("            ", "productions_if_inwards", cum->productions_if_inwards, /*last=*/true);
                        json << "          },\n";
                    }
                    // Nested per-Func warnings: this Func's canonical set (fires
                    // per canonical Func; every instance shows the same set), or
                    // [] if none. Written straight to the file (it can exceed
                    // json's buffer).
                    json << "          \"warnings\": ";
                    flush();
                    {
                        char **fw = pipeline_func_warnings[json_pipeline_pos];
                        const char *fws =
                            (fw && fw[fs->canonical_id]) ? fw[fs->canonical_id] : "[]";
                        fwrite(fws, strlen(fws), 1, f);
                    }
                    json << "\n";
                    json << "        }";

                    // Flush periodically so we don't overflow the buffer for
                    // pipelines with many funcs.
                    if (json.size() > 2048) {
                        flush();
                    }
                }
                json << "\n      ],\n";
                // The full text of the performance warnings that fired, one
                // string per warning, so consumers don't have to parse the
                // report table. Rendered while the report above was printed.
                // Written straight to the file (it can exceed json's buffer).
                json << "      \"warnings\": ";
                flush();
                const char *pw = pipeline_warnings[json_pipeline_pos];
                if (pw) {
                    fwrite(pw, strlen(pw), 1, f);
                } else {
                    fwrite("[]", 2, 1, f);
                }
                json << "\n";
                json << "    }";
            }
            json << (first_pipeline ? "" : "\n") << "  ]\n}\n";
            flush();
            fclose(f);
        }
    }

    if (pipeline_warnings) {
        for (int i = 0; i < num_pipelines; i++) {
            free(pipeline_warnings[i]);
        }
        free(pipeline_warnings);
    }
    if (pipeline_func_warnings) {
        int pi = 0;
        for (halide_profiler_pipeline_stats *p = s->pipelines; p;
             p = (halide_profiler_pipeline_stats *)(p->next)) {
            char **fw = pipeline_func_warnings[pi++];
            if (fw) {
                for (int j = 0; j < p->num_funcs; j++) {
                    free(fw[j]);
                }
                free(fw);
            }
        }
        free(pipeline_func_warnings);
    }
    if (pipeline_cumulative) {
        for (int i = 0; i < num_pipelines; i++) {
            free(pipeline_cumulative[i]);
        }
        free(pipeline_cumulative);
    }
}

WEAK void halide_profiler_report(void *user_context) {
    halide_profiler_state *s = halide_profiler_get_state();
    LockProfiler lock(s);
    halide_profiler_report_unlocked(user_context, s);
}

WEAK void halide_profiler_set_json_output(const char *path) {
    halide_profiler_state *s = halide_profiler_get_state();
    LockProfiler lock(s);
    free(profiler_json_output);
    profiler_json_output = nullptr;
    if (path) {
        size_t len = strlen(path) + 1;
        profiler_json_output = (char *)malloc(len);
        halide_abort_if_false(nullptr, profiler_json_output != nullptr);
        memcpy(profiler_json_output, path, len);
    }
}

WEAK void halide_profiler_reset_unlocked(halide_profiler_state *s) {
    while (s->pipelines) {
        halide_profiler_pipeline_stats *p = s->pipelines;
        s->pipelines = (halide_profiler_pipeline_stats *)(p->next);
        free(p->funcs);
        free(p);
    }
}

WEAK void halide_profiler_reset() {
    // WARNING: Do not call this method while any other halide
    // pipeline is running; halide_profiler_memory_allocate/free and
    // halide_profiler_stack_peak_update update the profiler pipeline's
    // state without grabbing the global profiler state's lock.
    halide_profiler_state *s = halide_profiler_get_state();
    LockProfiler lock(s);
    halide_profiler_reset_unlocked(s);
}

#ifndef WINDOWS
__attribute__((destructor))
#endif
WEAK void
halide_profiler_shutdown() {
    using namespace Halide::Runtime::Internal::Synchronization;

    halide_profiler_state *s = halide_profiler_get_state();
    if (!s->sampling_thread) {
        return;
    }

    int one = 1;
    atomic_store_relaxed(&(s->shutdown), &one);

#if TIMER_PROFILING
    // Wait for timer interrupt to fire and notice things are shutdown.
    // volatile should be the right tool to use to wait for storage to be
    // modified in a signal handler.
    typedef struct halide_thread *temp_t;
    volatile temp_t *storage = (volatile temp_t *)&s->sampling_thread;
    while (*storage != nullptr) {
    }
#else
    halide_join_thread(s->sampling_thread);
    s->sampling_thread = nullptr;
#endif

    // The join_thread should have waited for any running instances to
    // terminate.
    halide_debug_assert(nullptr, s->instances == nullptr);

    // Print results. No need to lock anything because we just shut
    // down the thread.
    halide_profiler_report_unlocked(nullptr, s);

    halide_profiler_reset_unlocked(s);
}

namespace {
#ifdef WINDOWS
WEAK void halide_windows_profiler_shutdown() {
    halide_profiler_state *s = halide_profiler_get_state();
    if (!s->sampling_thread) {
        return;
    }

    // On Windows it is unsafe to do anything with threads or critical
    // sections in a static destructor as it may run after threads
    // have been killed by the OS. Furthermore, may calls, even things
    // like EnterCriticalSection may be set to kill the process if
    // called during process shutdown. Hence this routine doesn't attempt
    // to clean up state as the destructor does on other platforms.

    // Print results. Avoid locking as it will cause problems and
    // nothing should be running.
    halide_profiler_report_unlocked(nullptr, s);
}
#endif
}  // namespace

}  // extern "C"
