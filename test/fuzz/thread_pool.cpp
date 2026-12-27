#include "Halide.h"

#include "fuzz_helpers.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// Fuzz test for the thread pool, and the lowering of parallel and async
// schedules that drives it. Each run generates a small random pipeline and a
// random legal schedule built from compute_at, store_at, hoist_storage,
// ring_buffer, async, split, reorder and parallel, which together produce
// nested parallel loops, forks, serial tasks, and semaphores. It then runs the
// pipeline from several threads at once, while changing the thread count and
// keep-awake state, and with injected failures, and compares each result to a
// serial reference. A watchdog reports a hang.

using namespace Halide;
using Halide::Internal::JITSharedRuntime;

// f(x, y) += in(x + dx, y + r) for r in [0, extent), if extent > 0.
struct Input {
    int func, dx, dy;
};

struct FuncDesc {
    // Func 0 is c0 * x + c1 * y + c2. The others mix their inputs.
    int c0 = 0, c1 = 0, c2 = 0;
    std::vector<Input> inputs;
    // An update f(x, y) += update.func(x + update.dx, y + r), r in [0, update_extent).
    Input update{0, 0, 0};
    int update_extent = 0;
    // Wrap the pure definition in require(y != fail_row, ...).
    bool require = false;
};

struct PipelineDesc {
    std::vector<FuncDesc> funcs;
    // The Funcs that call each Func.
    std::vector<std::set<int>> consumers;
    int width = 0, height = 0;
};

PipelineDesc generate_pipeline(FuzzingContext &fuzz) {
    PipelineDesc p;
    int n = fuzz.ConsumeIntegralInRange<int>(2, 7);
    p.funcs.resize(n);
    p.consumers.resize(n);
    p.width = fuzz.ConsumeIntegralInRange<int>(4, 40);
    p.height = fuzz.ConsumeIntegralInRange<int>(4, 40);
    p.funcs[0].c0 = fuzz.ConsumeIntegralInRange<int>(0, 5);
    // TODO: The simplifier drops require() calls whose value it can fold to a
    // constant, so make sure the values vary.
    p.funcs[0].c1 = fuzz.ConsumeIntegralInRange<int>(1, 5);
    p.funcs[0].c2 = fuzz.ConsumeIntegralInRange<int>(-5, 5);
    for (int i = 1; i < n; i++) {
        FuncDesc &f = p.funcs[i];
        // The first input is the previous Func, so that every Func is used.
        int num_inputs = fuzz.ConsumeIntegralInRange<int>(1, 3);
        for (int k = 0; k < num_inputs; k++) {
            Input in;
            in.func = k == 0 ? i - 1 : fuzz.ConsumeIntegralInRange<int>(0, i - 1);
            in.dx = fuzz.ConsumeIntegralInRange<int>(-1, 1);
            in.dy = fuzz.ConsumeIntegralInRange<int>(-1, 1);
            f.inputs.push_back(in);
            p.consumers[in.func].insert(i);
        }
        if (fuzz.ConsumeIntegralInRange<int>(0, 3) == 0) {
            f.update.func = fuzz.ConsumeIntegralInRange<int>(0, i - 1);
            f.update.dx = fuzz.ConsumeIntegralInRange<int>(-1, 1);
            f.update_extent = fuzz.ConsumeIntegralInRange<int>(1, 3);
            p.consumers[f.update.func].insert(i);
        }
    }
    for (int i = 0; i < n; i++) {
        p.funcs[i].require = fuzz.ConsumeIntegralInRange<int>(0, 3) == 0;
    }
    return p;
}

std::vector<Func> build_funcs(const PipelineDesc &p, const std::string &prefix,
                              const Param<int> &fail_row) {
    Var x("x"), y("y");
    std::vector<Func> f;
    for (int i = 0; i < (int)p.funcs.size(); i++) {
        f.emplace_back(prefix + std::to_string(i));
    }
    for (int i = 0; i < (int)p.funcs.size(); i++) {
        const FuncDesc &d = p.funcs[i];
        Expr e;
        if (i == 0) {
            e = cast<uint32_t>(x) * d.c0 + cast<uint32_t>(y) * d.c1 + cast<uint32_t>(d.c2);
        } else {
            e = cast<uint32_t>(i);
            for (const Input &in : d.inputs) {
                e = e * 3 + f[in.func](x + in.dx, y + in.dy);
            }
        }
        if (d.require) {
            e = require(y != fail_row, e, "injected failure");
        }
        f[i](x, y) = e;
        if (d.update_extent) {
            RDom r(0, d.update_extent);
            f[i](x, y) += f[d.update.func](x + d.update.dx, y + r);
        }
    }
    return f;
}

// A loop of the pipeline. Loop nests are written outermost first.
enum class Part {
    Whole,
    Outer,
    Inner
};

struct Loop {
    int func;
    char dim;
    Part part;
    int factor;
    bool parallel;
};
using Path = std::vector<Loop>;

struct FuncSched {
    bool inlined = false;
    // Where the Func is computed. Empty means root.
    Path compute;
    // How much of 'compute' encloses the storage, and the hoisted storage.
    int store = 0, hoist = -1;
    bool async = false;
    int ring = 0;
    // The Func's own pure loops.
    Path loops;
    bool update_parallel = false;
};

bool same_loop(const Loop &a, const Loop &b) {
    return a.func == b.func && a.dim == b.dim && a.part == b.part;
}

Var loop_var(char dim, Part part) {
    const char *suffix[] = {"", "o", "i"};
    return Var(std::string(1, dim) + suffix[(int)part]);
}

Var loop_var(const Loop &l) {
    return loop_var(l.dim, l.part);
}

// The loop nests the uses of a Func appear in.
std::vector<Path> use_paths(const PipelineDesc &p, const std::vector<FuncSched> &s, int i) {
    std::vector<Path> result;
    for (int c : p.consumers[i]) {
        if (s[c].inlined) {
            auto r = use_paths(p, s, c);
            result.insert(result.end(), r.begin(), r.end());
        } else if (p.funcs[c].update_extent) {
            // Don't compute things inside the loops of a Func with an update,
            // so that loop levels don't need to name a stage.
            result.push_back(s[c].compute);
        } else {
            Path path = s[c].compute;
            path.insert(path.end(), s[c].loops.begin(), s[c].loops.end());
            result.push_back(path);
        }
    }
    return result;
}

// The non-inlined Funcs that a Func's values end up in.
void effective_consumers(const PipelineDesc &p, const std::vector<FuncSched> &s, int i, std::set<int> &result) {
    for (int c : p.consumers[i]) {
        if (s[c].inlined) {
            effective_consumers(p, s, c, result);
        } else {
            result.insert(c);
        }
    }
}

// All Funcs that depend on Func i, directly or indirectly.
void all_consumers(const PipelineDesc &p, int i, std::set<int> &result) {
    for (int c : p.consumers[i]) {
        if (result.insert(c).second) {
            all_consumers(p, c, result);
        }
    }
}

Path choose_loops(FuzzingContext &fuzz, int func, int min_extent) {
    auto loops_of = [&](char dim, int k, bool split) -> Path {
        if (split) {
            return {{func, dim, Part::Outer, k, false}, {func, dim, Part::Inner, k, false}};
        }
        return {{func, dim, Part::Whole, 1, false}};
    };
    int ky = fuzz.ConsumeIntegralInRange<int>(1, 4);
    int kx = fuzz.ConsumeIntegralInRange<int>(1, 4);
    Path y_part = loops_of('y', ky, ky > 1 && ky <= min_extent && fuzz.ConsumeBool());
    Path x_part = loops_of('x', kx, kx > 1 && kx <= min_extent && fuzz.ConsumeIntegralInRange<int>(0, 2) == 0);
    Path loops = y_part;
    loops.insert(loops.end(), x_part.begin(), x_part.end());
    if (fuzz.ConsumeIntegralInRange<int>(0, 3) == 0) {
        loops = x_part;
        loops.insert(loops.end(), y_part.begin(), y_part.end());
    }
    for (Loop &l : loops) {
        l.parallel = fuzz.ConsumeIntegralInRange<int>(0, 2) == 0;
    }
    return loops;
}

LoopLevel level(const std::vector<Func> &f, const Path &path, int len) {
    if (len == 0) {
        return LoopLevel::root();
    }
    const Loop &l = path[len - 1];
    return LoopLevel(f[l.func], loop_var(l));
}

void apply_loops(Func f, const Path &loops, bool guard) {
    // TODO: ShiftInwards splits of a sliding window can read uninitialized
    // values of the window's producers.
    TailStrategy tail = guard ? TailStrategy::GuardWithIf : TailStrategy::Auto;
    for (const Loop &l : loops) {
        if (l.part == Part::Outer) {
            f.split(loop_var(l.dim, Part::Whole), loop_var(l.dim, Part::Outer),
                    loop_var(l.dim, Part::Inner), l.factor, tail);
        }
    }
    std::vector<VarOrRVar> order;
    for (int i = (int)loops.size() - 1; i >= 0; i--) {
        order.emplace_back(loop_var(loops[i]));
    }
    f.reorder(order);
    for (const Loop &l : loops) {
        if (l.parallel) {
            f.parallel(loop_var(l));
        }
    }
}

// Choose a random legal schedule.
std::vector<FuncSched> schedule(FuzzingContext &fuzz, const PipelineDesc &p) {
    const int n = (int)p.funcs.size();
    std::vector<FuncSched> s(n);
    const int min_extent = std::min(p.width, p.height);

    // Schedule consumers before producers, starting with the output.
    for (int i = n - 1; i >= 0; i--) {
        FuncSched &fs = s[i];
        bool has_update = p.funcs[i].update_extent > 0;
        if (i < n - 1 && !has_update && fuzz.ConsumeIntegralInRange<int>(0, 4) == 0) {
            fs.inlined = true;
            continue;
        }

        // A Func's loops can be computed at any loop that encloses all its
        // uses.
        std::vector<Path> uses = use_paths(p, s, i);
        Path common;
        if (!uses.empty()) {
            common = uses[0];
            for (const Path &u : uses) {
                size_t k = 0;
                while (k < common.size() && k < u.size() && same_loop(common[k], u[k])) {
                    k++;
                }
                common.resize(k);
            }
        }
        // The async Funcs that consume this one, directly or within their
        // loops.
        std::set<int> consumers, async_consumers;
        effective_consumers(p, s, i, consumers);
        for (int c : consumers) {
            if (s[c].async) {
                async_consumers.insert(c);
            }
            for (const Loop &l : s[c].compute) {
                if (s[l.func].async) {
                    async_consumers.insert(l.func);
                }
            }
        }

        std::set<int> transitive_consumers;
        all_consumers(p, i, transitive_consumers);

        bool ok = false;
        for (int attempt = 0; attempt < 10 && !ok; attempt++) {
            fs = FuncSched();
            int len = fuzz.ConsumeIntegralInRange<int>(0, 3) == 0 ? 0 : fuzz.ConsumeIntegralInRange<int>(0, (int)common.size());
            fs.compute.assign(common.begin(), common.begin() + len);
            // Storage can't be outside a parallel loop the Func is computed
            // within.
            int innermost_parallel = -1;
            for (int k = 0; k < len; k++) {
                if (common[k].parallel) {
                    innermost_parallel = k;
                }
            }
            fs.store = fuzz.ConsumeIntegralInRange<int>(innermost_parallel + 1, len);
            fs.async = i < n - 1 && fuzz.ConsumeBool();
            // TODO: An async sliding window can recompute values its consumer
            // is reading, which is only benign if the recomputation never
            // stores intermediate values.
            fs.async &= !(has_update && fs.store < len);
            if (fs.async && fs.store == len && innermost_parallel + 1 < len &&
                fuzz.ConsumeIntegralInRange<int>(0, 2) == 0) {
                fs.hoist = fuzz.ConsumeIntegralInRange<int>(innermost_parallel + 1, len - 1);
                fs.ring = fuzz.ConsumeIntegralInRange<int>(1, 3);
            }
            // A Func computed between the storage and compute_at of an async
            // consumer must itself be async and stored outside the
            // consumer's storage.
            ok = true;
            for (int c : async_consumers) {
                const FuncSched &cs = s[c];
                int cs_store = cs.hoist >= 0 ? cs.hoist : cs.store;
                if (cs.async && cs_store < len && len <= (int)cs.compute.size() &&
                    !(fs.async && fs.store < cs_store)) {
                    ok = false;
                }
            }
            // TODO: A producer sliding over the same loop as its consumer,
            // direct or indirect, may not slide back far enough to cover the
            // consumer's warm-up.
            for (int c : transitive_consumers) {
                const FuncSched &cs = s[c];
                for (int k = fs.store; k < len; k++) {
                    for (int m = cs.store; m < (int)cs.compute.size(); m++) {
                        if (same_loop(fs.compute[k], cs.compute[m])) {
                            ok = false;
                        }
                    }
                }
                // TODO: Likewise for a producer computed strictly between the
                // outermost and innermost loops its consumer slides over.
                for (int m = cs.store + 1; len > 0 && m + 1 < (int)cs.compute.size(); m++) {
                    if (same_loop(fs.compute[len - 1], cs.compute[m])) {
                        ok = false;
                    }
                }
            }
            // TODO: An async Func folded over a loop of a Func with a
            // GuardWithIf split can fail to compile, or release its whole fold
            // on the loop's last iteration even though the guarded tail made
            // that iteration's footprint smaller. The excess accumulates when
            // the storage is outside the loop's enclosing loop.
            for (int m = fs.store + 1; fs.async && m < len; m++) {
                const FuncSched &cs = s[fs.compute[m].func];
                if (cs.store < (int)cs.compute.size()) {
                    ok = false;
                }
            }
            // TODO: An async Func stored between an async consumer's storage
            // and its compute_at, but computed within it, gets separate
            // folding semaphores on each side of the consumer's fork, and
            // deadlocks.
            for (int m = 0; fs.async && m < len; m++) {
                const FuncSched &cs = s[fs.compute[m].func];
                int cs_store = cs.hoist >= 0 ? cs.hoist : cs.store;
                if (cs.async && cs_store < fs.store &&
                    fs.store < (int)cs.compute.size()) {
                    ok = false;
                }
            }
        }
        if (!ok) {
            fs = FuncSched();
        }
        fs.loops = choose_loops(fuzz, i, min_extent);
    }

    for (int i = n - 1; i >= 0; i--) {
        if (!s[i].inlined && p.funcs[i].update_extent) {
            s[i].update_parallel = fuzz.ConsumeBool();
        }
    }
    return s;
}

void apply_schedule(const PipelineDesc &p, const std::vector<FuncSched> &s, std::vector<Func> &f) {
    const int n = (int)p.funcs.size();
    for (int i = n - 1; i >= 0; i--) {
        const FuncSched &fs = s[i];
        if (fs.inlined) {
            continue;
        }
        Func &fi = f[i];
        if (i < n - 1) {
            int len = (int)fs.compute.size();
            fi.compute_at(level(f, fs.compute, len));
            if (fs.store < len) {
                fi.store_at(level(f, fs.compute, fs.store));
            }
            if (fs.hoist >= 0) {
                fi.hoist_storage(level(f, fs.compute, fs.hoist));
                fi.ring_buffer(fs.ring);
            }
            if (fs.async) {
                fi.async();
            }
        }
        apply_loops(fi, fs.loops, fs.store < (int)fs.compute.size());
        if (p.funcs[i].update_extent) {
            if (fs.update_parallel) {
                fi.update().parallel(Var("y"));
            } else {
                fi.update().unscheduled();
            }
        }
    }
}

std::string call_source(const Input &in, const std::string &y) {
    std::ostringstream s;
    s << "f" << in.func << "(x";
    if (in.dx) {
        s << (in.dx > 0 ? " + " : " - ") << std::abs(in.dx);
    }
    s << ", " << y << ")";
    return s.str();
}

std::string level_source(const Path &path, int len) {
    if (len == 0) {
        return "root";
    }
    const Loop &l = path[len - 1];
    return "f" + std::to_string(l.func) + ", " + loop_var(l).name();
}

// The pipeline and schedule as C++, mirroring build_funcs and apply_schedule.
std::string pipeline_source(const PipelineDesc &p, const std::vector<FuncSched> &s) {
    const int n = (int)p.funcs.size();
    std::ostringstream o;
    o << "// " << p.width << " x " << p.height << "\n"
      << "Param<int> fail_row(\"fail_row\");\n"
      << "Var x(\"x\"), y(\"y\"), xo(\"xo\"), xi(\"xi\"), yo(\"yo\"), yi(\"yi\");\n";
    for (int i = 0; i < n; i++) {
        o << "Func f" << i << "(\"f" << i << "\");\n";
    }
    for (int i = 0; i < n; i++) {
        const FuncDesc &d = p.funcs[i];
        std::string e;
        if (i == 0) {
            e = "cast<uint32_t>(x) * " + std::to_string(d.c0) + " + cast<uint32_t>(y) * " +
                std::to_string(d.c1) + " + cast<uint32_t>(" + std::to_string(d.c2) + ")";
        } else {
            e = "cast<uint32_t>(" + std::to_string(i) + ")";
            for (const Input &in : d.inputs) {
                std::string y = in.dy == 0 ? "y" : in.dy > 0 ? "y + 1" :
                                                               "y - 1";
                e = "(" + e + ") * 3 + " + call_source(in, y);
            }
        }
        if (d.require) {
            e = "require(y != fail_row, " + e + ", \"injected failure\")";
        }
        o << "f" << i << "(x, y) = " << e << ";\n";
        if (d.update_extent) {
            o << "{\n    RDom r(0, " << d.update_extent << ");\n    f" << i << "(x, y) += "
              << call_source(d.update, "y + r") << ";\n}\n";
        }
    }
    for (int i = n - 1; i >= 0; i--) {
        const FuncSched &fs = s[i];
        if (fs.inlined) {
            continue;
        }
        o << "f" << i;
        if (i < n - 1) {
            int len = (int)fs.compute.size();
            o << (len == 0 ? ".compute_root()" : ".compute_at(" + level_source(fs.compute, len) + ")");
            if (fs.store < len) {
                o << (fs.store == 0 ? ".store_root()" : ".store_at(" + level_source(fs.compute, fs.store) + ")");
            }
            if (fs.hoist >= 0) {
                o << (fs.hoist == 0 ? ".hoist_storage_root()" : ".hoist_storage(" + level_source(fs.compute, fs.hoist) + ")")
                  << ".ring_buffer(" << fs.ring << ")";
            }
            if (fs.async) {
                o << ".async()";
            }
        }
        std::string tail = fs.store < (int)fs.compute.size() ? ", TailStrategy::GuardWithIf" : "";
        for (const Loop &l : fs.loops) {
            if (l.part == Part::Outer) {
                o << ".split(" << l.dim << ", " << l.dim << "o, " << l.dim << "i, " << l.factor << tail << ")";
            }
        }
        o << ".reorder(";
        for (int k = (int)fs.loops.size() - 1; k >= 0; k--) {
            o << loop_var(fs.loops[k]).name() << (k ? ", " : ")");
        }
        for (const Loop &l : fs.loops) {
            if (l.parallel) {
                o << ".parallel(" << loop_var(l).name() << ")";
            }
        }
        o << ";\n";
        if (p.funcs[i].update_extent) {
            o << "f" << i << (fs.update_parallel ? ".update().parallel(y);\n" : ".update().unscheduled();\n");
        }
    }
    return o.str();
}

// The watchdog's view of the current run.
std::mutex current_mutex;
std::string current_src;
std::atomic<int64_t> last_progress{0};

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void progress() {
    last_progress = now_ms();
}

struct ErrorReporter : CompileTimeErrorReporter {
    void warning(const char *msg) override {
        fprintf(stderr, "%s", msg);
    }
    [[noreturn]] void error(const char *msg) override {
        std::lock_guard<std::mutex> lock(current_mutex);
        fprintf(stderr, "%s\nPipeline:\n%s", msg, current_src.c_str());
        fflush(stderr);
        abort();
    }
};

void start_watchdog() {
    static std::once_flag once;
    std::call_once(once, []() {
        static ErrorReporter reporter;
        set_custom_compile_time_error_reporter(&reporter);
        progress();
        std::thread([]() {
            const std::string env = Internal::get_env_variable("HL_THREAD_POOL_FUZZ_TIMEOUT");
            const int64_t timeout_ms = (env.empty() ? 60 : atoi(env.c_str())) * 1000;
            while (true) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (now_ms() - last_progress > timeout_ms) {
                    std::lock_guard<std::mutex> lock(current_mutex);
                    fprintf(stderr, "No progress for %d s. Deadlock?\n%s",
                            (int)(timeout_ms / 1000), current_src.c_str());
                    fflush(stderr);
                    abort();
                }
            }
        }).detach();
    });
}

void ignore_error(JITUserContext *, const char *) {
}

constexpr int no_failure = -1000000;

struct Result {
    int error;
    Buffer<uint32_t> out;
};

Result run(Callable &c, const PipelineDesc &p, int fail_row) {
    JITUserContext ctx;
    ctx.handlers.custom_error = ignore_error;
    Result r{0, Buffer<uint32_t>(p.width, p.height)};
    r.error = c(&ctx, fail_row, r.out);
    return r;
}

// Pure-C++ reference evaluator matching the compute_root() serial pipeline,
// avoiding a second LLVM JIT compilation on every fuzz iteration.
Result eval_reference(const PipelineDesc &p, int fail_row) {
    const int n = (int)p.funcs.size();
    std::vector<int> xmin(n, 0), xmax(n, p.width - 1);
    std::vector<int> ymin(n, 0), ymax(n, p.height - 1);
    std::vector<bool> live(n, false);
    live[n - 1] = true;

    auto expand = [&](int idx, int x0, int x1, int y0, int y1) {
        if (!live[idx]) {
            live[idx] = true;
            xmin[idx] = x0;
            xmax[idx] = x1;
            ymin[idx] = y0;
            ymax[idx] = y1;
        } else {
            xmin[idx] = std::min(xmin[idx], x0);
            xmax[idx] = std::max(xmax[idx], x1);
            ymin[idx] = std::min(ymin[idx], y0);
            ymax[idx] = std::max(ymax[idx], y1);
        }
    };

    for (int i = n - 1; i >= 1; i--) {
        if (!live[i]) {
            continue;
        }
        const FuncDesc &d = p.funcs[i];
        for (const Input &in : d.inputs) {
            expand(in.func, xmin[i] + in.dx, xmax[i] + in.dx, ymin[i] + in.dy, ymax[i] + in.dy);
        }
        if (d.update_extent) {
            expand(d.update.func, xmin[i] + d.update.dx, xmax[i] + d.update.dx,
                   ymin[i], ymax[i] + d.update_extent - 1);
        }
    }

    std::vector<Buffer<uint32_t>> bufs(n);
    for (int i = 0; i < n; i++) {
        if (!live[i]) {
            continue;
        }
        const FuncDesc &d = p.funcs[i];
        if (d.require && fail_row >= ymin[i] && fail_row <= ymax[i]) {
            return Result{-1, Buffer<uint32_t>(p.width, p.height)};
        }
        Buffer<uint32_t> b(xmax[i] - xmin[i] + 1, ymax[i] - ymin[i] + 1);
        b.set_min(xmin[i], ymin[i]);
        for (int y = ymin[i]; y <= ymax[i]; y++) {
            for (int x = xmin[i]; x <= xmax[i]; x++) {
                uint32_t v = 0;
                if (i == 0) {
                    v = static_cast<uint32_t>(x) * static_cast<uint32_t>(d.c0) +
                        static_cast<uint32_t>(y) * static_cast<uint32_t>(d.c1) +
                        static_cast<uint32_t>(d.c2);
                } else {
                    v = static_cast<uint32_t>(i);
                    for (const Input &in : d.inputs) {
                        v = v * 3u + bufs[in.func](x + in.dx, y + in.dy);
                    }
                }
                b(x, y) = v;
            }
        }
        if (d.update_extent) {
            for (int r = 0; r < d.update_extent; r++) {
                for (int y = ymin[i]; y <= ymax[i]; y++) {
                    for (int x = xmin[i]; x <= xmax[i]; x++) {
                        b(x, y) += bufs[d.update.func](x + d.update.dx, y + r);
                    }
                }
            }
        }
        bufs[i] = std::move(b);
    }

    return Result{0, std::move(bufs[n - 1])};
}

FUZZ_TEST(thread_pool, FuzzingContext &fuzz) {
    start_watchdog();
    progress();

    Target target = get_jit_target_from_environment();
    PipelineDesc p = generate_pipeline(fuzz);
    Param<int> fail_row("fail_row");

    std::vector<FuncSched> sched = schedule(fuzz, p);
    std::string src = pipeline_source(p, sched);
    {
        std::lock_guard<std::mutex> lock(current_mutex);
        current_src = src;
    }
    std::vector<Func> f = build_funcs(p, "f", fail_row);
    apply_schedule(p, sched, f);
    Callable test = f.back().compile_to_callable({fail_row}, target);
    progress();

    // Choose each caller's calls, and compute the expected results.
    int num_callers = fuzz.ConsumeIntegralInRange<int>(1, 3);
    std::vector<std::vector<int>> calls(num_callers);
    std::map<int, Result> expected;
    for (auto &c : calls) {
        int reps = fuzz.ConsumeIntegralInRange<int>(1, 3);
        for (int k = 0; k < reps; k++) {
            int row = fuzz.ConsumeIntegralInRange<int>(0, 3) == 0 ?
                          fuzz.ConsumeIntegralInRange<int>(-2, p.height + 1) :
                          no_failure;
            c.push_back(row);
            if (!expected.count(row)) {
                expected.emplace(row, eval_reference(p, row));
            }
        }
    }
    if (expected.count(no_failure) && expected.at(no_failure).error) {
        fprintf(stderr, "Reference failed without an injected failure\n%s", src.c_str());
        return 1;
    }

    std::atomic<bool> failed{false};
    std::atomic<int> callers_running{num_callers};
    std::vector<std::thread> callers;
    for (auto &c : calls) {
        callers.emplace_back([&, c]() {
            for (int row : c) {
                Result got = run(test, p, row);
                const Result &want = expected.at(row);
                // Schedules may compute more than the reference does, so they
                // may hit an injected failure the reference doesn't, but not
                // the other way around.
                bool bad = false;
                if (want.error) {
                    bad = !got.error;
                } else if (!got.error) {
                    for (int y = 0; y < p.height && !bad; y++) {
                        for (int x = 0; x < p.width && !bad; x++) {
                            if (got.out(x, y) != want.out(x, y)) {
                                fprintf(stderr, "out(%d, %d) = %u instead of %u\n",
                                        x, y, got.out(x, y), want.out(x, y));
                                bad = true;
                            }
                        }
                    }
                } else {
                    bad = row == no_failure;
                }
                if (bad) {
                    fprintf(stderr, "Wrong result with fail_row = %d (error %d, expected %d)\n",
                            row, got.error, want.error);
                    failed = true;
                }
                progress();
            }
            callers_running--;
        });
    }

    // Change the thread pool's configuration while the callers run.
    static const int thread_counts[] = {1, 2, 3, 4, 7, 16};
    int keep_awake = 0;
    int old_threads = JITSharedRuntime::set_num_threads(fuzz.PickValueInArray(thread_counts));
    while (callers_running > 0) {
        std::this_thread::sleep_for(std::chrono::microseconds(fuzz.ConsumeIntegralInRange<int>(0, 2000)));
        switch (fuzz.ConsumeIntegralInRange<int>(0, 3)) {
        case 0:
            JITSharedRuntime::set_num_threads(fuzz.PickValueInArray(thread_counts));
            break;
        case 1:
            if (keep_awake < 2) {
                JITSharedRuntime::thread_pool_keep_awake(true);
                keep_awake++;
            }
            break;
        case 2:
            if (keep_awake > 0) {
                JITSharedRuntime::thread_pool_keep_awake(false);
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
        JITSharedRuntime::thread_pool_keep_awake(false);
        keep_awake--;
    }
    JITSharedRuntime::set_num_threads(old_threads);
    if (fuzz.ConsumeIntegralInRange<int>(0, 7) == 0) {
        using shutdown_fn = void (*)();
        auto shutdown = (shutdown_fn)JITSharedRuntime::find_symbol(target, "halide_shutdown_thread_pool");
        if (shutdown) {
            shutdown();
        }
    }

    if (failed) {
        fprintf(stderr, "Pipeline:\n%s", src.c_str());
        return 1;
    }
    return 0;
}
