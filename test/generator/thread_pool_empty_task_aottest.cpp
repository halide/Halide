#include "HalideBuffer.h"
#include "HalideRuntime.h"
#include "thread_pool_empty_task.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

// Regression test for zero-extent tasks in a halide_do_parallel_tasks group.
// A Fork lowers to one task per branch, so a branch whose parallel loop turns
// out to be empty at runtime arrives with extent 0 next to branches that have
// work to do. Those have to run, and only those.

namespace {

constexpr int kTasks = 3;
constexpr auto kHangTimeout = std::chrono::seconds(60);

std::atomic<int> ran[kTasks];

int task(void *, int, int, uint8_t *closure, void *) {
    ran[*(const int *)closure]++;
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    // The pipeline is only here to link a runtime into this test.
    Halide::Runtime::Buffer<int> out(8);
    if (thread_pool_empty_task(out) != 0) {
        printf("Pipeline failed\n");
        return 1;
    }

    // A dropped task leaves the group waiting forever rather than returning,
    // so fail loudly instead of hanging the test suite.
    std::thread watchdog([]() {
        std::this_thread::sleep_for(kHangTimeout);
        printf("Timed out waiting for halide_do_parallel_tasks\n");
        fflush(stdout);
        std::_Exit(1);
    });
    watchdog.detach();

    int which[kTasks];
    for (int i = 0; i < kTasks; i++) {
        which[i] = i;
    }

    for (int empty = 0; empty < kTasks; empty++) {
        halide_parallel_task_t tasks[kTasks] = {};
        for (int i = 0; i < kTasks; i++) {
            tasks[i].fn = task;
            tasks[i].closure = (uint8_t *)&which[i];
            tasks[i].name = "task";
            tasks[i].extent = (i == empty) ? 0 : 1;
            ran[i] = 0;
        }

        if (halide_do_parallel_tasks(nullptr, kTasks, tasks, nullptr) != halide_error_code_success) {
            printf("halide_do_parallel_tasks failed\n");
            return 1;
        }

        for (int i = 0; i < kTasks; i++) {
            const int expected = (i == empty) ? 0 : 1;
            if (ran[i] != expected) {
                printf("With task %d empty, task %d ran %d times instead of %d\n",
                       empty, i, (int)ran[i], expected);
                return 1;
            }
        }
    }

    printf("Success!\n");
    return 0;
}
