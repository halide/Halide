#include "HalideRuntime.h"

#include "common.h"
#include "printer.h"

using namespace Halide::Runtime::Internal;

extern "C" {

// halide_profiler_report() is stubbed out by the test harness, so drive the
// reporter directly.
void halide_profiler_report_unlocked(void *user_context, halide_profiler_state *s);

// Runtime entry points the reporter links against but this test never
// reaches: they belong to starting an instance, the sampling thread, and
// writing a JSON report.
int halide_error_out_of_memory(void *user_context) {
    return halide_error_code_out_of_memory;
}
void *halide_fopen(const char *filename, const char *type) {
    return nullptr;
}
int64_t halide_current_time_ns(void *user_context) {
    return 0;
}
int halide_get_num_threads() {
    return 1;
}
void halide_join_thread(struct halide_thread *thread) {
}
void halide_sleep_us(void *user_context, int us) {
}
struct halide_thread *halide_spawn_thread(void (*f)(void *), void *closure) {
    return nullptr;
}
int halide_start_clock(void *user_context) {
    return halide_error_code_success;
}
}

namespace {

// A Func nested inside another gets an entry parented to the enclosing one, so
// a chain of compute_at'd Funcs produces an entry per Func, each the parent of
// the next. The report indents each row by its depth in that tree.
constexpr int num_funcs = 256;

char names[num_funcs][8];

}  // namespace

int main(int argc, char **argv) {
    void *user_context = (void *)1;

    halide_profiler_func_stats funcs[num_funcs] = {};
    for (int i = 0; i < num_funcs; i++) {
        char *dst = names[i];
        *dst++ = 'f';
        dst = halide_int64_to_string(dst, names[i] + sizeof(names[i]), i, 1);
        funcs[i].name = names[i];
        funcs[i].parent = i - 1;
        funcs[i].canonical_id = i;
        funcs[i].kind = halide_profiler_func_kind_func;
        funcs[i].buffer_func_id = -1;
        funcs[i].time = 1000;
        funcs[i].productions = 1;
    }

    halide_profiler_pipeline_stats pipeline = {};
    pipeline.name = "deeply_nested_pipeline";
    pipeline.funcs = funcs;
    pipeline.num_funcs = num_funcs;
    pipeline.runs = 1;
    pipeline.billed_runs = 1;
    pipeline.samples = num_funcs;
    pipeline.time = 1000 * num_funcs;
    pipeline.native_vector_bytes = 16;

    halide_profiler_state state = {};
    state.pipelines = &pipeline;

    halide_profiler_report_unlocked(user_context, &state);

    // The reporter only reads the stats it is handed.
    for (int i = 0; i < num_funcs; i++) {
        HALIDE_CHECK(user_context, funcs[i].parent == i - 1);
        HALIDE_CHECK(user_context, funcs[i].name == names[i]);
    }

    print(user_context) << "Success!\n";
    return 0;
}
