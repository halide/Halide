#include "HalideBuffer.h"
#include "HalideRuntime.h"
#include "thread_pool_empty_tasks.h"

#include <atomic>
#include <cstdio>

// Check that halide_do_parallel_tasks skips tasks with no iterations, and still
// runs every other task in the group.

namespace {

constexpr int kTasks = 6;
const int extents[kTasks] = {0, 3, 1, 0, 0, 2};
std::atomic<int> iterations[kTasks];

int count_iterations(void *, int min, int extent, uint8_t *closure, void *) {
    iterations[*(int *)closure] += extent;
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    Halide::Runtime::Buffer<int> out(8);
    if (thread_pool_empty_tasks(out) != 0) {
        printf("Pipeline failed\n");
        return 1;
    }

    int ids[kTasks];
    halide_parallel_task_t tasks[kTasks] = {};
    for (int i = 0; i < kTasks; i++) {
        ids[i] = i;
        iterations[i] = 0;
        tasks[i].fn = count_iterations;
        tasks[i].closure = (uint8_t *)&ids[i];
        tasks[i].name = "count_iterations";
        tasks[i].extent = extents[i];
        tasks[i].serial = i % 2;
    }

    if (halide_do_parallel_tasks(nullptr, kTasks, tasks, nullptr) != halide_error_code_success) {
        printf("halide_do_parallel_tasks failed\n");
        return 1;
    }

    for (int i = 0; i < kTasks; i++) {
        if (iterations[i] != extents[i]) {
            printf("Task %d ran %d iterations instead of %d\n", i, (int)iterations[i], extents[i]);
            return 1;
        }
    }

    printf("Success!\n");
    return 0;
}
