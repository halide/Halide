// Fuzz the thread pool in the compiled Halide runtime.
//
// Each round generates random programs in a tiny IR that mirrors the Stmt
// nodes LowerParallelTasks handles (parallel and serial loops, Fork, Acquire,
// semaphore release), and interprets them, entering the task system exactly
// as Halide-generated code would: the same task decomposition, the same
// min_threads, and the same choice between halide_do_par_for and
// halide_do_parallel_tasks. Several caller threads run programs at once while
// the main thread changes the thread count, toggles keep-awake, and shuts the
// pool down between rounds.
//
// It checks that every loop iteration runs exactly once, serial tasks run in
// order one at a time, tasks don't start before the semaphores they acquire
// have been released, no semaphore units are left over, errors propagate, and
// nothing hangs.
//
// Usage: generator_aot_thread_pool_fuzz [seed] [rounds]
//        generator_aot_thread_pool_fuzz program <caller seed> [reps]
// HL_THREAD_POOL_FUZZ_PRINT=1 prints each program. HL_THREAD_POOL_FUZZ_TIMEOUT
// sets the deadlock watchdog in seconds (default 60).

#include "HalideRuntime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

enum class Kind {
    Leaf,
    Release,
    Block,
    Alloc,
    ParFor,
    SerialFor,
    Acquire,
    Fork,
};

struct Node {
    Kind kind;
    // ParFor, SerialFor
    int min = 0, extent = 1;
    // Acquire, Release
    int sem = 0, count = 0;
    // Alloc: the semaphores [first_sem, first_sem + num_sems) live in its body,
    // and start at initial.
    int first_sem = 0, num_sems = 0, initial = 0;
    // Leaf
    int leaf = -1;
    bool may_fail = false;
    // Preorder index, to identify nodes in diagnostics.
    int id = 0;
    // Block: statements. Loops, Acquire, Alloc: {body}. Fork: {first, rest}.
    std::vector<std::unique_ptr<Node>> kids;

    explicit Node(Kind k)
        : kind(k) {
    }
    const Node *body() const {
        return kids[0].get();
    }
};

using NodePtr = std::unique_ptr<Node>;

struct Program {
    NodePtr root;
    int num_leaves = 0;
    int num_sems = 0;
    std::vector<int64_t> expected;
};

int fail_code(int leaf) {
    return -1000 - leaf;
}

std::atomic<uint64_t> current_seed{0};

[[noreturn]] void fatal(const char *msg, uint64_t seed) {
    printf("thread_pool_fuzz failure (seed %llu): %s\n", (unsigned long long)seed, msg);
    fflush(stdout);
    abort();
}

// ---- Program generation ----

struct ProgramGenerator {
    std::mt19937_64 rng;
    Program &p;

    ProgramGenerator(uint64_t seed, Program &p)
        : rng(seed), p(p) {
    }

    int rand_int(int lo, int hi) {
        return std::uniform_int_distribution<int>(lo, hi)(rng);
    }

    bool chance(int n) {
        return rand_int(0, n - 1) == 0;
    }

    NodePtr make(Kind k, NodePtr body = nullptr) {
        NodePtr n = std::make_unique<Node>(k);
        if (body) {
            n->kids.push_back(std::move(body));
        }
        return n;
    }

    NodePtr block(NodePtr a, NodePtr b) {
        NodePtr n = make(Kind::Block);
        n->kids.push_back(std::move(a));
        n->kids.push_back(std::move(b));
        return n;
    }

    NodePtr fork(NodePtr a, NodePtr b) {
        NodePtr n = make(Kind::Fork);
        n->kids.push_back(std::move(a));
        n->kids.push_back(std::move(b));
        return n;
    }

    NodePtr loop(Kind k, int extent, NodePtr body) {
        NodePtr n = make(k, std::move(body));
        n->min = rand_int(-2, 2);
        n->extent = extent;
        return n;
    }

    NodePtr release(int sem, int count) {
        NodePtr n = make(Kind::Release);
        n->sem = sem;
        n->count = count;
        return n;
    }

    // An Acquire chain over the given semaphores, wrapped around body.
    NodePtr acquire(const std::vector<std::pair<int, int>> &semaphores, NodePtr body) {
        for (auto it = semaphores.rbegin(); it != semaphores.rend(); it++) {
            NodePtr n = make(Kind::Acquire, std::move(body));
            n->sem = it->first;
            n->count = it->second;
            body = std::move(n);
        }
        return body;
    }

    // Failing a task stops it releasing semaphores, which would hang its
    // consumers, so nothing that runs before a release may fail.
    NodePtr leaf(bool in_producer) {
        NodePtr n = make(Kind::Leaf);
        n->leaf = p.num_leaves++;
        n->may_fail = !in_producer && chance(12);
        return n;
    }

    NodePtr stmt(int depth, bool in_producer) {
        if (depth <= 0) {
            return leaf(in_producer);
        }
        switch (rand_int(0, 8)) {
        case 0:
            return leaf(in_producer);
        case 1:
            return block(stmt(depth - 1, in_producer), stmt(depth - 1, in_producer));
        case 2:
        case 3:
            return loop(Kind::ParFor, rand_int(1, 8), stmt(depth - 1, in_producer));
        case 4:
            return loop(Kind::SerialFor, rand_int(1, 3), stmt(depth - 1, in_producer));
        case 5: {
            // A Fork with no semaphores, possibly cascaded.
            NodePtr rest = stmt(depth - 1, in_producer);
            if (chance(3)) {
                rest = fork(stmt(depth - 1, in_producer), std::move(rest));
            }
            return fork(stmt(depth - 1, in_producer), std::move(rest));
        }
        case 6:
            return ring(depth, in_producer);
        default:
            return async(depth, in_producer);
        }
    }

    // A producer that releases count units of sem per iteration, n times.
    NodePtr producer(int depth, int sem, int count, int n) {
        NodePtr body = stmt(depth - 1, true);
        switch (rand_int(0, 2)) {
        case 0:
            return loop(Kind::SerialFor, n, block(std::move(body), release(sem, count)));
        case 1:
            return loop(Kind::ParFor, n, block(std::move(body), release(sem, count)));
        default:
            return block(std::move(body), release(sem, count * n));
        }
    }

    // A consumer that acquires each (sem, count) n times, and releases
    // out_count units of out_sem per acquisition if out_sem >= 0.
    NodePtr consumer(int depth, bool in_producer,
                     const std::vector<std::pair<int, int>> &semaphores,
                     int out_sem, int out_count, int n) {
        bool releases = out_sem >= 0;
        auto inner = [&](int times) {
            NodePtr body = stmt(depth - 1, in_producer || releases);
            if (releases) {
                body = block(std::move(body), release(out_sem, out_count * times));
            }
            return body;
        };
        switch (rand_int(0, 2)) {
        case 0:
            // A serial task with semaphores.
            return loop(Kind::SerialFor, n, acquire(semaphores, inner(1)));
        case 1: {
            // A single task acquiring everything at once.
            std::vector<std::pair<int, int>> all = semaphores;
            for (auto &s : all) {
                s.second *= n;
            }
            return acquire(all, inner(n));
        }
        default: {
            // Standalone acquires inside a serial loop.
            NodePtr body = acquire(semaphores, inner(1));
            if (chance(2)) {
                body = block(stmt(depth - 1, in_producer || releases), std::move(body));
            }
            return loop(Kind::SerialFor, n, std::move(body));
        }
        }
    }

    // An async ring buffer: each iteration of a loop, which may be parallel,
    // takes one of a few slots and gives it back when done. This is the only
    // way Halide puts an Acquire in a parallel loop whose semaphore lives
    // outside it, so parallel loops never wait on a semaphore released by a
    // sibling task.
    NodePtr ring(int depth, bool in_producer) {
        NodePtr alloc = make(Kind::Alloc);
        int s = p.num_sems++;
        alloc->first_sem = s;
        alloc->num_sems = 1;
        alloc->initial = rand_int(1, 3);
        NodePtr body = acquire({{s, 1}}, block(stmt(depth - 1, in_producer), release(s, 1)));
        alloc->kids.push_back(loop(chance(2) ? Kind::ParFor : Kind::SerialFor,
                                   rand_int(1, 6), std::move(body)));
        return alloc;
    }

    NodePtr async(int depth, bool in_producer) {
        NodePtr alloc = make(Kind::Alloc);
        alloc->first_sem = p.num_sems;
        int n = rand_int(1, 5);
        auto new_sem = [&]() { return p.num_sems++; };
        std::vector<NodePtr> branches;
        switch (rand_int(0, 2)) {
        case 0: {
            int s = new_sem(), k = rand_int(1, 2);
            branches.push_back(producer(depth, s, k, n));
            branches.push_back(consumer(depth, in_producer, {{s, k}}, -1, 0, n));
            break;
        }
        case 1: {
            // A chain: producer -> middle -> consumer.
            int s0 = new_sem(), k0 = rand_int(1, 2);
            int s1 = new_sem(), k1 = rand_int(1, 2);
            branches.push_back(producer(depth, s0, k0, n));
            branches.push_back(consumer(depth, in_producer, {{s0, k0}}, s1, k1, n));
            branches.push_back(consumer(depth, in_producer, {{s1, k1}}, -1, 0, n));
            break;
        }
        default: {
            // Two producers feeding one consumer.
            int s0 = new_sem(), k0 = rand_int(1, 2);
            int s1 = new_sem(), k1 = rand_int(1, 2);
            branches.push_back(producer(depth, s0, k0, n));
            branches.push_back(producer(depth, s1, k1, n));
            branches.push_back(consumer(depth, in_producer, {{s0, k0}, {s1, k1}}, -1, 0, n));
            break;
        }
        }
        alloc->num_sems = p.num_sems - alloc->first_sem;
        if (chance(4)) {
            std::shuffle(branches.begin(), branches.end(), rng);
        }
        NodePtr f = std::move(branches.back());
        branches.pop_back();
        while (!branches.empty()) {
            f = fork(std::move(branches.back()), std::move(f));
            branches.pop_back();
        }
        alloc->kids.push_back(std::move(f));
        return alloc;
    }
};

void compute_expected(const Node *s, int64_t mult, Program &p) {
    if (s->kind == Kind::Leaf) {
        p.expected[s->leaf] = mult;
        return;
    }
    if (s->kind == Kind::ParFor || s->kind == Kind::SerialFor) {
        mult *= s->extent;
    }
    for (const auto &k : s->kids) {
        compute_expected(k.get(), mult, p);
    }
}

void number_nodes(Node *s, int &next_id) {
    s->id = next_id++;
    for (auto &k : s->kids) {
        number_nodes(k.get(), next_id);
    }
}

Program generate_program(uint64_t seed) {
    for (uint64_t attempt = 0;; attempt++) {
        Program p;
        ProgramGenerator g(seed * 7919 + attempt, p);
        p.root = g.stmt(g.rand_int(1, 4), false);
        p.expected.resize(p.num_leaves);
        compute_expected(p.root.get(), 1, p);
        int64_t total = 0;
        for (int64_t e : p.expected) {
            total += e;
        }
        if (total <= 2000) {
            int next_id = 0;
            number_nodes(p.root.get(), next_id);
            return p;
        }
    }
}

// ---- Mirror of LowerParallelTasks ----

std::pair<const Node *, int> skip_acquires(const Node *s) {
    int count = 0;
    while (s->kind == Kind::Acquire) {
        count++;
        s = s->body();
    }
    return {s, count};
}

// Mirrors MinThreads in LowerParallelTasks.cpp.
int min_threads(const Node *s) {
    switch (s->kind) {
    case Kind::Leaf:
    case Kind::Release:
        return 0;
    case Kind::Block: {
        int r = 0;
        for (const auto &k : s->kids) {
            r = std::max(r, min_threads(k.get()));
        }
        return r;
    }
    case Kind::Alloc:
        return min_threads(s->body());
    case Kind::ParFor: {
        int r = min_threads(s->body());
        return r > 0 ? r + 1 : 0;
    }
    case Kind::SerialFor: {
        auto a = skip_acquires(s->body());
        if (a.second > 0) {
            return min_threads(a.first) + 1;
        }
        return min_threads(s->body());
    }
    case Kind::Acquire:
        return min_threads(skip_acquires(s).first) + 1;
    case Kind::Fork: {
        int total = 0, direct = 0;
        auto branch = [&](const Node *b) {
            auto a = skip_acquires(b);
            direct += a.second;
            total += min_threads(a.first);
        };
        const Node *node = s;
        while (node) {
            branch(node->kids[0].get());
            const Node *rest = node->kids[1].get();
            if (rest->kind == Kind::Fork) {
                node = rest;
            } else {
                branch(rest);
                node = nullptr;
            }
        }
        return (direct == 0 && total == 0) ? 0 : total + 1;
    }
    }
    return 0;
}

struct Task {
    const Node *node, *body;
    std::vector<std::pair<int, int>> semaphores;
    int min = 0, extent = 1;
    bool serial = false;
    int min_threads = 0;
};

// Mirrors get_parallel_tasks in LowerParallelTasks.cpp.
void get_tasks(const Node *s, std::vector<Task> &tasks) {
    const Node *acq = nullptr;
    bool is_loop = s->kind == Kind::ParFor || s->kind == Kind::SerialFor;
    if (is_loop && s->body()->kind == Kind::Acquire) {
        acq = s->body();
    } else if (s->kind == Kind::Acquire) {
        acq = s;
    }
    Task t;
    if (s->kind == Kind::Fork) {
        get_tasks(s->kids[0].get(), tasks);
        get_tasks(s->kids[1].get(), tasks);
        return;
    } else if (!is_loop && acq) {
        while (acq->kind == Kind::Acquire) {
            t.semaphores.emplace_back(acq->sem, acq->count);
            acq = acq->body();
        }
        t.body = acq;
    } else if (s->kind == Kind::ParFor) {
        t.body = s->body();
        t.min = s->min;
        t.extent = s->extent;
    } else if (s->kind == Kind::SerialFor && acq) {
        while (acq->kind == Kind::Acquire) {
            t.semaphores.emplace_back(acq->sem, acq->count);
            acq = acq->body();
        }
        t.body = acq;
        t.min = s->min;
        t.extent = s->extent;
        t.serial = true;
    } else {
        t.body = s;
    }
    t.node = s;
    t.min_threads = min_threads(t.body);
    tasks.push_back(std::move(t));
}

// ---- Interpreter ----

struct SemState {
    halide_semaphore_t sem;
    int initial = 0;
    std::atomic<int> released{0}, acquired{0};
};

struct Env {
    const Env *parent;
    int first, num;
    SemState *states;
};

struct Caller {
    uint64_t seed;
    std::unique_ptr<std::atomic<int64_t>[]> counts;
};

struct Ctx {
    Caller *caller;
    const Env *env;
    void *task_parent;
};

SemState *lookup(const Ctx &ctx, int sem) {
    for (const Env *e = ctx.env; e; e = e->parent) {
        if (sem >= e->first && sem < e->first + e->num) {
            return &e->states[sem - e->first];
        }
    }
    fatal("semaphore not in scope", ctx.caller->seed);
}

struct TaskClosure {
    const Task *task;
    Ctx ctx;
    std::unique_ptr<std::atomic<int>[]> hits, finished;
    std::atomic<int> next{0};
    std::atomic<bool> busy{false};
};

// The task closures of in-flight parallel calls, so the watchdog can report
// what's stuck.
std::mutex live_closures_mutex;
std::set<TaskClosure *> live_closures;

void dump_live_closures() {
    std::lock_guard<std::mutex> lock(live_closures_mutex);
    printf("In-flight tasks:\n");
    for (TaskClosure *c : live_closures) {
        const Task &t = *c->task;
        printf("  node #%d%s [%d, %d) min_threads %d:", t.node->id, t.serial ? " serial" : "",
               t.min, t.min + t.extent, t.min_threads);
        for (const auto &sem : t.semaphores) {
            SemState *st = lookup(c->ctx, sem.first);
            printf(" (acquires s%d %d: initial %d released %d acquired %d)", sem.first, sem.second,
                   st->initial, st->released.load(), st->acquired.load());
        }
        printf("\n    started:");
        for (int i = 0; i < t.extent; i++) {
            printf(" %d", c->hits[i].load());
        }
        printf("  finished:");
        for (int i = 0; i < t.extent; i++) {
            printf(" %d", c->finished[i].load());
        }
        printf("\n");
    }
}

int exec(const Node *s, const Ctx &ctx);

int run_iteration(TaskClosure *c, int i, void *task_parent) {
    const Task &t = *c->task;
    uint64_t seed = c->ctx.caller->seed;
    if (i < t.min || i >= t.min + t.extent) {
        fatal("task iteration out of range", seed);
    }
    int idx = i - t.min;
    if (c->hits[idx]++ != 0) {
        fatal("task iteration ran twice", seed);
    }
    if (t.serial) {
        if (c->busy.exchange(true)) {
            fatal("serial task iterations ran concurrently", seed);
        }
        if (c->next.load() != idx) {
            fatal("serial task iterations ran out of order", seed);
        }
    }
    for (const auto &s : t.semaphores) {
        SemState *st = lookup(c->ctx, s.first);
        int acquired = (st->acquired += s.second);
        if (acquired > st->released.load() + st->initial) {
            fatal("task ran before its semaphore was released", seed);
        }
    }
    Ctx ctx = c->ctx;
    ctx.task_parent = task_parent;
    int r = exec(t.body, ctx);
    c->finished[idx]++;
    if (t.serial) {
        c->next = idx + 1;
        c->busy = false;
    }
    return r;
}

int par_for_fn(void *user_context, int i, uint8_t *closure) {
    TaskClosure *c = (TaskClosure *)closure;
    if (user_context != c->ctx.caller) {
        fatal("wrong user_context", c->ctx.caller->seed);
    }
    return run_iteration(c, i, nullptr);
}

int loop_task_fn(void *user_context, int min, int extent, uint8_t *closure, void *task_parent) {
    TaskClosure *c = (TaskClosure *)closure;
    if (user_context != c->ctx.caller) {
        fatal("wrong user_context", c->ctx.caller->seed);
    }
    if (task_parent == nullptr) {
        fatal("null task_parent", c->ctx.caller->seed);
    }
    for (int i = min; i < min + extent; i++) {
        int r = run_iteration(c, i, task_parent);
        if (r) {
            return r;
        }
    }
    return 0;
}

int parallel_call(const Node *s, const Ctx &ctx) {
    std::vector<Task> tasks;
    get_tasks(s, tasks);
    int n = (int)tasks.size();

    std::vector<std::unique_ptr<TaskClosure>> closures;
    for (const Task &t : tasks) {
        auto c = std::make_unique<TaskClosure>();
        c->task = &t;
        c->ctx = ctx;
        c->hits.reset(new std::atomic<int>[t.extent]);
        c->finished.reset(new std::atomic<int>[t.extent]);
        for (int i = 0; i < t.extent; i++) {
            c->hits[i] = 0;
            c->finished[i] = 0;
        }
        closures.push_back(std::move(c));
    }
    {
        std::lock_guard<std::mutex> lock(live_closures_mutex);
        for (auto &c : closures) {
            live_closures.insert(c.get());
        }
    }

    int r;
    if (n == 1 &&
        tasks[0].min_threads == 0 &&
        tasks[0].semaphores.empty() &&
        ctx.task_parent == nullptr) {
        r = halide_do_par_for(ctx.caller, par_for_fn, tasks[0].min, tasks[0].extent,
                              (uint8_t *)closures[0].get());
    } else {
        std::vector<halide_parallel_task_t> ht(n);
        std::vector<std::vector<halide_semaphore_acquire_t>> acquires(n);
        for (int i = 0; i < n; i++) {
            const Task &t = tasks[i];
            for (const auto &sem : t.semaphores) {
                acquires[i].push_back({&lookup(ctx, sem.first)->sem, sem.second});
            }
            ht[i].fn = loop_task_fn;
            ht[i].closure = (uint8_t *)closures[i].get();
            ht[i].name = "fuzz_task";
            ht[i].semaphores = acquires[i].data();
            ht[i].num_semaphores = (int)acquires[i].size();
            ht[i].min = t.min;
            ht[i].extent = t.extent;
            ht[i].min_threads = t.min_threads;
            ht[i].serial = t.serial;
        }
        r = halide_do_parallel_tasks(ctx.caller, n, ht.data(), ctx.task_parent);
    }
    {
        std::lock_guard<std::mutex> lock(live_closures_mutex);
        for (auto &c : closures) {
            live_closures.erase(c.get());
        }
    }

    if (r == 0) {
        for (int i = 0; i < n; i++) {
            for (int j = 0; j < tasks[i].extent; j++) {
                if (closures[i]->hits[j] != 1) {
                    fatal("task iteration skipped", ctx.caller->seed);
                }
            }
        }
    }
    return r;
}

void spin(uint32_t iters) {
    volatile uint32_t x = 0;
    for (uint32_t i = 0; i < iters; i++) {
        x = x + i;
    }
}

int run_leaf(const Node *s, const Ctx &ctx) {
    thread_local std::minstd_rand rng(std::hash<std::thread::id>()(std::this_thread::get_id()));
    ctx.caller->counts[s->leaf]++;
    uint32_t r = rng();
    if ((r & 63) == 0) {
        std::this_thread::yield();
    } else if ((r & 63) == 1) {
        spin(20000);
    } else {
        spin((r >> 8) & 255);
    }
    if (s->may_fail && ((r >> 16) & 7) == 0) {
        return fail_code(s->leaf);
    }
    return 0;
}

int exec(const Node *s, const Ctx &ctx) {
    switch (s->kind) {
    case Kind::Leaf:
        return run_leaf(s, ctx);
    case Kind::Release: {
        SemState *st = lookup(ctx, s->sem);
        st->released += s->count;
        halide_semaphore_release(&st->sem, s->count);
        return 0;
    }
    case Kind::Block:
        for (const auto &k : s->kids) {
            if (int r = exec(k.get(), ctx)) {
                return r;
            }
        }
        return 0;
    case Kind::Alloc: {
        std::unique_ptr<SemState[]> states(new SemState[s->num_sems]);
        for (int i = 0; i < s->num_sems; i++) {
            halide_semaphore_init(&states[i].sem, s->initial);
            states[i].initial = s->initial;
        }
        Env env{ctx.env, s->first_sem, s->num_sems, states.get()};
        Ctx inner = ctx;
        inner.env = &env;
        int r = exec(s->body(), inner);
        if (r == 0) {
            for (int i = 0; i < s->num_sems; i++) {
                if (states[i].released != states[i].acquired ||
                    halide_semaphore_try_acquire(&states[i].sem, s->initial + 1)) {
                    fatal("semaphore units left over", ctx.caller->seed);
                }
            }
        }
        return r;
    }
    case Kind::SerialFor:
        if (s->body()->kind == Kind::Acquire) {
            return parallel_call(s, ctx);
        }
        for (int i = 0; i < s->extent; i++) {
            if (int r = exec(s->body(), ctx)) {
                return r;
            }
        }
        return 0;
    case Kind::ParFor:
    case Kind::Acquire:
    case Kind::Fork:
        return parallel_call(s, ctx);
    }
    return 0;
}

// ---- Driver ----

void print_program(const Node *s, int indent) {
    printf("%*s", indent * 2, "");
    printf("#%d ", s->id);
    switch (s->kind) {
    case Kind::Leaf:
        printf("leaf %d%s\n", s->leaf, s->may_fail ? " (may fail)" : "");
        break;
    case Kind::Release:
        printf("release s%d %d\n", s->sem, s->count);
        break;
    case Kind::Block:
        printf("block\n");
        break;
    case Kind::Alloc:
        printf("alloc s%d..s%d = %d\n", s->first_sem, s->first_sem + s->num_sems - 1, s->initial);
        break;
    case Kind::ParFor:
        printf("parallel for [%d, %d) (min_threads %d)\n", s->min, s->min + s->extent, min_threads(s));
        break;
    case Kind::SerialFor:
        printf("serial for [%d, %d) (min_threads %d)\n", s->min, s->min + s->extent, min_threads(s));
        break;
    case Kind::Acquire:
        printf("acquire s%d %d (min_threads %d)\n", s->sem, s->count, min_threads(s));
        break;
    case Kind::Fork:
        printf("fork (min_threads %d)\n", min_threads(s));
        break;
    }
    for (const auto &k : s->kids) {
        print_program(k.get(), indent + 1);
    }
}

std::atomic<uint64_t> progress{0};

std::string get_env(const char *name) {
#ifdef _MSC_VER
    char buf[64];
    size_t read = 0;
    if (getenv_s(&read, buf, name) != 0 || read == 0) {
        return "";
    }
    return buf;
#else
    const char *v = getenv(name);
    return v ? v : "";
#endif
}

void run_caller(uint64_t seed, int reps) {
    Program p = generate_program(seed);
    if (!get_env("HL_THREAD_POOL_FUZZ_PRINT").empty()) {
        printf("Program for seed %llu:\n", (unsigned long long)seed);
        print_program(p.root.get(), 1);
        fflush(stdout);
    }
    Caller caller;
    caller.seed = seed;
    caller.counts.reset(new std::atomic<int64_t>[p.num_leaves]);
    for (int rep = 0; rep < reps; rep++) {
        for (int i = 0; i < p.num_leaves; i++) {
            caller.counts[i] = 0;
        }
        Ctx ctx{&caller, nullptr, nullptr};
        int r = exec(p.root.get(), ctx);
        if (r == 0) {
            for (int i = 0; i < p.num_leaves; i++) {
                if (caller.counts[i] != p.expected[i]) {
                    fatal("leaf ran the wrong number of times", seed);
                }
            }
        } else {
            if (r > fail_code(0) || r <= fail_code(p.num_leaves)) {
                fatal("unexpected error code", seed);
            }
            for (int i = 0; i < p.num_leaves; i++) {
                if (caller.counts[i] > p.expected[i]) {
                    fatal("leaf ran too many times", seed);
                }
            }
        }
        progress++;
    }
}

int main(int argc, char **argv) {
    const std::string timeout_env = get_env("HL_THREAD_POOL_FUZZ_TIMEOUT");
    const int timeout_seconds = timeout_env.empty() ? 60 : atoi(timeout_env.c_str());

    std::atomic<bool> done{false};
    std::atomic<int> round_in_progress{-1};
    std::thread watchdog([&]() {
        uint64_t last = progress;
        auto last_change = std::chrono::steady_clock::now();
        while (!done) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            uint64_t p = progress;
            auto now = std::chrono::steady_clock::now();
            if (p != last) {
                last = p;
                last_change = now;
            } else if (now - last_change > std::chrono::seconds(timeout_seconds)) {
                printf("thread_pool_fuzz: no progress for %ds in round %d (seed %llu). Deadlock?\n",
                       timeout_seconds, round_in_progress.load(), (unsigned long long)current_seed.load());
                dump_live_closures();
                fflush(stdout);
                abort();
            }
        }
    });

    if (argc > 2 && std::string(argv[1]) == "program") {
        // Run one caller's program alone, to reproduce a failure.
        current_seed = strtoull(argv[2], nullptr, 10);
        run_caller(current_seed, argc > 3 ? atoi(argv[3]) : 100);
        done = true;
        watchdog.join();
        printf("Success!\n");
        return 0;
    }

    uint64_t seed = argc > 1 ? strtoull(argv[1], nullptr, 10) : 0;
    int rounds = argc > 2 ? atoi(argv[2]) : 300;

    const int hw = std::max(1, (int)std::thread::hardware_concurrency());
    const int thread_counts[] = {0, 1, 2, 3, 4, 7, 16, hw};

    std::mt19937_64 rng(seed);
    auto rand_int = [&](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); };

    for (int round = 0; round < rounds; round++) {
        uint64_t round_seed = seed * 1000003 + round;
        round_in_progress = round;
        current_seed = round_seed;

        int keep_awake = 0;
        if (rand_int(0, 3) == 0) {
            halide_thread_pool_keep_awake(true);
            keep_awake++;
        }
        halide_set_num_threads(thread_counts[rand_int(0, 7)]);

        int num_callers = rand_int(1, 4);
        std::atomic<int> callers_running{num_callers};
        std::vector<std::thread> callers;
        for (int c = 0; c < num_callers; c++) {
            uint64_t s = round_seed * 8 + c;
            int reps = rand_int(1, 4);
            callers.emplace_back([s, reps, &callers_running]() {
                run_caller(s, reps);
                callers_running--;
            });
        }

        while (callers_running > 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(rand_int(0, 2000)));
            switch (rand_int(0, 3)) {
            case 0:
                halide_set_num_threads(thread_counts[rand_int(0, 7)]);
                break;
            case 1:
                if (keep_awake < 2) {
                    halide_thread_pool_keep_awake(true);
                    keep_awake++;
                }
                break;
            case 2:
                if (keep_awake > 0) {
                    halide_thread_pool_keep_awake(false);
                    keep_awake--;
                }
                break;
            default:
                break;
            }
        }
        for (auto &t : callers) {
            t.join();
        }
        while (keep_awake > 0) {
            halide_thread_pool_keep_awake(false);
            keep_awake--;
        }
        if (rand_int(0, 3) == 0) {
            halide_shutdown_thread_pool();
        }
        progress++;
    }

    done = true;
    watchdog.join();
    halide_shutdown_thread_pool();

    printf("Success!\n");
    return 0;
}
